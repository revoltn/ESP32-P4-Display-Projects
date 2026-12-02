"""Live view (milestone M3, technical approach 5.6 and 4.2-4.3).

One Blink live session per camera, shared by every viewer of that camera:

    Blink relay --MPEG-TS--> normaliser (FFmpeg) --TS--> fan-out --+--> browsers: the TS as is, over a
                                                                    |    WebSocket (mpegts.js plays it)
                                                                    +--> each display: FFmpeg -> JPEG
                                                                    |    frames 800x1120, rotated, with
                                                                    |    the credit rule (4.1)
                                                                    +--> each display: FFmpeg -> PCM
                                                                         16 kHz mono, 20 ms frames

The normaliser is madmachinations' (gateway.py): video copied, audio to AAC, stream headers repeated
every 0.1 s, so a viewer can join at any time. Here it also repeats the H.264 parameter sets before
every key frame, and the fan-out passes whole 188-byte packets only.

Rules (code study 3.2, technical approach 5.6):

- B19 one live view per Sync Module: opening another camera on the same one ends the first
  ("preempted"; that camera then waits 10 s).
- B18 at most 4 viewers; a viewer that cannot keep up is dropped, never waited for.
- B20 first video within 30 s of the relay connecting; 25 s without data is a stall.
- B23 the session lingers ``linger_s`` after its last viewer, then ends.
- B24 ``cap_s`` (5 minutes, Blink's own limit without a plan), then ``rest_s`` before that camera
  can be opened again.
- B25 no automatic retry; after a failure the camera waits 120 s.
- B26 at most ``opens_per_hour`` sessions per camera.
- B22 teardown in blink_cloud (STOP, 0.3 s, close, command done), always.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import secrets
import struct
import time
from collections import deque
from collections.abc import Callable
from dataclasses import dataclass
from typing import TYPE_CHECKING, Any

from starlette.websockets import WebSocket, WebSocketDisconnect, WebSocketState

from . import messages
from .blink import BlinkUnavailable, LiveUpstream

if TYPE_CHECKING:
    from .hub import Hub

log = logging.getLogger(__name__)

FIRST_VIDEO_S = 30.0  # B20
STALL_S = 25.0  # B20
FAIL_COOLDOWN_S = 120.0  # B25
PREEMPTED_COOLDOWN_S = 10.0  # B19
PREEMPT_PAUSE_S = 1.0  # B19
OPEN_TIMEOUT_S = 45.0  # the live-view request plus the relay connection
VIEWERS_MAX = 4  # B18
CONNECT_WITHIN_S = 10.0  # a viewer opens its socket within this after asking
STATE_EVERY_S = 5.0
ACK_TIMEOUT_S = 10.0  # 4.2: acknowledgements double as keepalive
CREDIT = 2  # 4.1: at most two frames unacknowledged
JPEG_HARD_CAP = 256 * 1024  # 3.8
TS_PACKET = 188
TS_CHUNK = 188 * 174  # about 32 KiB, as madmachinations reads
TS_QUEUE_CHUNKS = 64  # at most 2 MiB queued per viewer (madmachinations)
AUDIO_FRAME = 640  # 20 ms of 16 kHz mono s16le
AUDIO_QUEUE_FRAMES = 10  # 200 ms; older frames are dropped (3.9)
FRAME_HEADER = struct.Struct("<2sBBIIHH")  # 'B','J', ver, flags, seq, pts_ms, w, h (4.3)
AUDIO_HEADER = struct.Struct("<BBH")  # type (1 = PCM), flags, seq

ENDED_TEXT = {
    "cap": "Live view reached its 5-minute limit",
    "stopped": "Live view stopped",
    "preempted": "Another camera on the same Sync Module was opened",
    "blink_ended": "Blink ended the live view",
    "no_video": "The camera sent no video within 30 s",
    "stalled": "The video stopped arriving",
    "relay_failed": "Blink's live-view relay could not be reached",
    "relay_ended": "Blink's live-view relay closed the stream",
    "hub_stopping": "The hub is restarting",
    "normaliser_failed": "The hub could not read the camera's stream",
}


class LiveRefused(Exception):
    """A live view cannot start (or be joined) now. Maps to an HTTP answer."""

    def __init__(self, status: int, reason: str, detail: str, retry_after_s: int | None = None) -> None:
        super().__init__(detail)
        self.status, self.reason, self.detail, self.retry_after_s = status, reason, detail, retry_after_s


@dataclass(frozen=True)
class VideoSpec:
    """What a display asks for (4.3). The hub delivers exactly w x h, already turned by ``rot``."""

    w: int = 800
    h: int = 1120
    rot: int = 90  # degrees counter-clockwise, as for stills
    fit: str = "contain"
    fps_max: int = 15
    q: int = 60


def _qscale(quality: int) -> int:
    """JPEG quality 30-90 to FFmpeg's MJPEG scale (2 = best): 60 -> 8, 70 -> 6, 90 -> 2."""
    return max(2, min(31, round((100 - quality) / 5)))


def display_video_args(ffmpeg: str, spec: VideoSpec) -> list[str]:
    turned = spec.rot in (90, 270)
    land_w, land_h = (spec.h, spec.w) if turned else (spec.w, spec.h)
    if spec.fit == "cover":
        fit = f"scale={land_w}:{land_h}:force_original_aspect_ratio=increase,crop={land_w}:{land_h}"
    else:
        fit = (f"scale={land_w}:{land_h}:force_original_aspect_ratio=decrease,"
               f"pad={land_w}:{land_h}:(ow-iw)/2:(oh-ih)/2:black")
    turn = {90: ",transpose=2", 270: ",transpose=1", 180: ",hflip,vflip"}.get(spec.rot, "")
    return [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+genpts+nobuffer", "-flags", "low_delay", "-probesize", "32768", "-analyzeduration", "500000",
        "-f", "mpegts", "-i", "pipe:0", "-an", "-sn",
        "-vf", f"fps={spec.fps_max},{fit}{turn},format=yuvj420p",
        # Baseline, 4:2:0, the standard Huffman tables written into every frame, no restart markers (3.8).
        "-c:v", "mjpeg", "-q:v", str(_qscale(spec.q)), "-huffman", "default", "-flags:v", "+bitexact",
        "-f", "mjpeg", "pipe:1",
    ]


def display_audio_args(ffmpeg: str) -> list[str]:
    return [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+nobuffer", "-probesize", "32768", "-analyzeduration", "500000",
        "-f", "mpegts", "-i", "pipe:0", "-vn", "-sn", "-map", "0:a:0?",
        "-ac", "1", "-ar", "16000", "-f", "s16le", "pipe:1",
    ]


def normaliser_args(ffmpeg: str) -> list[str]:
    """madmachinations gateway.py, plus the parameter sets before every key frame."""
    return [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+genpts", "-probesize", "32768", "-analyzeduration", "1000000",
        "-f", "mpegts", "-i", "pipe:0",
        "-map", "0:v:0", "-map", "0:a:0?",
        "-c:v", "copy", "-bsf:v", "dump_extra",
        "-c:a", "aac", "-b:a", "64k", "-ac", "1",
        "-mpegts_flags", "+resend_headers", "-pat_period", "0.1", "-flush_packets", "1",
        "-f", "mpegts", "pipe:1",
    ]


async def _stop_process(proc: asyncio.subprocess.Process | None) -> None:
    if proc is None or proc.returncode is not None:
        return
    with contextlib.suppress(ProcessLookupError):
        proc.kill()
    with contextlib.suppress(Exception):
        await asyncio.wait_for(proc.wait(), 5)


async def _spawn(args: list[str]) -> asyncio.subprocess.Process:
    return await asyncio.create_subprocess_exec(
        *args, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
    )


async def _drain(stream: asyncio.StreamReader | None, keep: deque[str] | None = None) -> None:
    """Read FFmpeg's error output so it never blocks. Kept only as short lines, for one log line."""
    if stream is None:
        return
    while line := await stream.readline():
        if keep is not None:
            keep.append(line.decode("utf-8", "replace").strip()[:200])


async def _feed(queue: asyncio.Queue, proc: asyncio.subprocess.Process) -> None:
    """TS chunks from a fan-out queue into a process. Ends when the fan-out ends."""
    assert proc.stdin is not None
    try:
        while (chunk := await queue.get()) is not None:
            proc.stdin.write(chunk)
            await asyncio.wait_for(proc.stdin.drain(), 10)
    except (BrokenPipeError, ConnectionResetError, TimeoutError):
        pass
    finally:
        with contextlib.suppress(Exception):
            proc.stdin.close()


class Fanout:
    """Bounded queues of TS chunks, one per consumer. A full queue drops its consumer (B18)."""

    def __init__(self) -> None:
        self._queues: set[asyncio.Queue] = set()
        self.closed = False
        self.bytes = 0

    def attach(self, limit: int = TS_QUEUE_CHUNKS) -> asyncio.Queue:
        """``limit`` 0 = never dropped and nothing lost at the end (the recorder; a session is at most ``cap_s`` long)."""
        queue: asyncio.Queue = asyncio.Queue(limit)
        if self.closed:
            queue.put_nowait(None)
        else:
            self._queues.add(queue)
        return queue

    def detach(self, queue: asyncio.Queue) -> None:
        self._queues.discard(queue)

    @staticmethod
    def _finish(queue: asyncio.Queue) -> None:
        while not queue.empty():
            queue.get_nowait()
        queue.put_nowait(None)

    def put(self, chunk: bytes) -> None:
        self.bytes += len(chunk)
        for queue in tuple(self._queues):
            if queue.full():
                self._queues.discard(queue)
                self._finish(queue)
            else:
                queue.put_nowait(chunk)

    def close(self) -> None:
        self.closed = True
        for queue in tuple(self._queues):
            if queue.maxsize <= 0:
                queue.put_nowait(None)  # unbounded: what is queued is still wanted
            else:
                self._finish(queue)
        self._queues.clear()


class TsAligner:
    """Cuts a byte stream into whole 188-byte TS packets, so any chunk can start a new viewer."""

    def __init__(self) -> None:
        self._buf = bytearray()

    def push(self, data: bytes) -> bytes:
        self._buf += data
        if self._buf and self._buf[0] != 0x47:
            start = self._buf.find(b"\x47")
            while start != -1 and start + TS_PACKET < len(self._buf) and self._buf[start + TS_PACKET] != 0x47:
                start = self._buf.find(b"\x47", start + 1)
            if start == -1:
                self._buf.clear()
                return b""
            del self._buf[:start]
        whole = len(self._buf) - len(self._buf) % TS_PACKET
        out = bytes(self._buf[:whole])
        del self._buf[:whole]
        return out


class JpegSplitter:
    """Cuts FFmpeg's MJPEG stream into frames (SOI ... EOI; no thumbnails, so the first EOI ends it)."""

    def __init__(self) -> None:
        self._buf = bytearray()

    def push(self, data: bytes) -> list[bytes]:
        self._buf += data
        frames: list[bytes] = []
        while True:
            start = self._buf.find(b"\xff\xd8")
            if start == -1:
                self._buf.clear()
                return frames
            end = self._buf.find(b"\xff\xd9", start + 2)
            if end == -1:
                if start:
                    del self._buf[:start]
                return frames
            frames.append(bytes(self._buf[start:end + 2]))
            del self._buf[:end + 2]


class Viewer:
    def __init__(self, kind: str, who: str) -> None:
        self.id = secrets.token_hex(4)
        self.kind = kind  # "browser" or "display"
        self.who = who


class LiveSession:
    def __init__(self, manager: LiveManager, camera_id: str, camera_name: str, blink_name: str, network_hint: str | None) -> None:
        self.manager = manager
        self.sid = "lv_" + secrets.token_hex(6)
        self.camera_id, self.camera_name, self.blink_name = camera_id, camera_name, blink_name
        self.network: str | None = network_hint
        self.state = "starting"
        self.reason = ""
        self.detail = ""
        now = time.monotonic()
        self.created = now
        self.opened_at: float | None = None  # relay connected
        self.video_at: float | None = None  # first normalised bytes
        self.last_bytes_at: float | None = None
        self.ended_at: float | None = None
        self.hold_until = now + CONNECT_WITHIN_S
        self.empty_since: float | None = None
        self.viewers: dict[str, Viewer] = {}
        self.fanout = Fanout()
        self.listeners: set[Callable[[dict[str, Any]], None]] = set()
        self.stop_reason: str | None = None
        self.upstream: LiveUpstream | None = None  # while connected; talk.py writes to it
        self.talker: str | None = None  # one talker at a time (talk.py)
        self._stop = asyncio.Event()
        self.task: asyncio.Task | None = None
        self.cap_s = float(manager.cfg().cap_s)
        self.linger_s = float(manager.cfg().linger_s)

    @property
    def alive(self) -> bool:
        return self.state in ("starting", "streaming")

    def remaining_s(self) -> int | None:
        if self.video_at is None or self.opened_at is None or not self.alive:
            return None
        return max(0, int(self.opened_at + self.cap_s - time.monotonic()))

    def snapshot(self) -> dict[str, Any]:
        return {
            "t": "live", "sid": self.sid, "camera": self.camera_id, "state": self.state,
            "reason": self.reason, "detail": self.detail, "remaining_s": self.remaining_s(),
        }

    def hold(self) -> None:
        """Someone asked for this session: keep it open until their socket arrives."""
        self.hold_until = max(self.hold_until, time.monotonic() + CONNECT_WITHIN_S)

    def _announce(self) -> None:
        snap = self.snapshot()
        for listener in tuple(self.listeners):
            with contextlib.suppress(Exception):
                listener(snap)
        self.manager.hub.bus.publish(
            messages.LiveMsg(sid=self.sid, camera=self.camera_id, state=self.state, reason=self.reason,
                             detail=self.detail or None, remaining_s=snap["remaining_s"]),
            to=["web"],
        )

    def _set(self, state: str, reason: str = "", detail: str = "") -> None:
        self.state, self.reason, self.detail = state, reason, detail
        self._announce()

    def request_stop(self, reason: str) -> None:
        if self.stop_reason is None:
            self.stop_reason = reason
        self._stop.set()

    # ---- viewers ----------------------------------------------------------------------------------

    def join(self, kind: str, who: str) -> Viewer:
        if not self.alive:
            raise LiveRefused(410, "live_over", ENDED_TEXT.get(self.reason, "This live view has ended"))
        if len(self.viewers) >= VIEWERS_MAX:
            raise LiveRefused(409, "too_many_viewers", f"At most {VIEWERS_MAX} viewers per camera")
        viewer = Viewer(kind, who)
        self.viewers[viewer.id] = viewer
        self.empty_since = None
        return viewer

    def leave(self, viewer: Viewer) -> None:
        self.viewers.pop(viewer.id, None)
        if not self.viewers:
            self.empty_since = time.monotonic()

    # ---- the session ------------------------------------------------------------------------------

    async def run(self) -> None:
        upstream: LiveUpstream | None = None
        proc: asyncio.subprocess.Process | None = None
        tasks: list[asyncio.Task] = []
        reason, failed, detail = "stopped", False, ""
        errors: deque[str] = deque(maxlen=5)
        try:
            self._announce()
            try:
                upstream = await asyncio.wait_for(self.manager.hub.blink.live_open(self.blink_name), OPEN_TIMEOUT_S)
            except BlinkUnavailable as exc:
                reason, failed, detail = exc.reason, True, str(exc)
                return
            except TimeoutError:
                reason, failed, detail = "relay_failed", True, "Blink did not answer the live-view request in time"
                return
            self.network = upstream.network
            self.upstream = upstream
            self.opened_at = time.monotonic()
            proc = await _spawn(normaliser_args(self.manager.hub.settings.ffmpeg))
            feed = asyncio.create_task(self._feed_normaliser(upstream, proc), name=f"live-feed-{self.camera_id}")
            read = asyncio.create_task(self._read_normaliser(proc), name=f"live-read-{self.camera_id}")
            ended = asyncio.create_task(upstream.ended(), name=f"live-cmd-{self.camera_id}")
            watch = asyncio.create_task(self._watch(), name=f"live-watch-{self.camera_id}")
            tasks = [feed, read, ended, watch, asyncio.create_task(_drain(proc.stderr, errors))]
            done, _ = await asyncio.wait({feed, read, ended, watch}, return_when=asyncio.FIRST_COMPLETED)
            first = next(t for t in (watch, ended, feed, read) if t in done)
            exc = first.exception()
            if first is watch and exc is None:
                reason, failed = first.result()
            elif first is ended and exc is None:
                reason, failed = ended.result(), self.video_at is None
            elif isinstance(exc, BlinkUnavailable):
                reason, failed, detail = exc.reason, self.video_at is None, str(exc)
            elif exc is not None and not isinstance(exc, asyncio.CancelledError):
                reason, failed, detail = "normaliser_failed", True, type(exc).__name__
            else:  # a pipe ended without an error: the relay or the normaliser closed
                reason = "relay_ended" if first is feed else "normaliser_failed"
                failed = self.video_at is None
        except asyncio.CancelledError:
            reason, failed = self.stop_reason or "hub_stopping", False
        except Exception:
            log.exception("live: the session for %s failed", self.camera_id)
            reason, failed = "normaliser_failed", True
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            self.fanout.close()
            await _stop_process(proc)
            self.upstream = None
            if upstream is not None:
                await upstream.close()
            if reason == "normaliser_failed" and errors:
                log.warning("live: FFmpeg said: %s", " | ".join(errors))
            self.ended_at = time.monotonic()
            self._set("error" if failed else "ended", reason, detail or ENDED_TEXT.get(reason, ""))
            self.manager._session_over(self, reason, failed)

    async def _feed_normaliser(self, upstream: LiveUpstream, proc: asyncio.subprocess.Process) -> None:
        assert proc.stdin is not None
        try:
            async for payload in upstream.packets():
                proc.stdin.write(payload)
                await asyncio.wait_for(proc.stdin.drain(), 10)
        finally:
            with contextlib.suppress(Exception):
                proc.stdin.close()

    async def _read_normaliser(self, proc: asyncio.subprocess.Process) -> None:
        assert proc.stdout is not None
        aligner = TsAligner()
        while chunk := await proc.stdout.read(TS_CHUNK):
            packets = aligner.push(chunk)
            if not packets:
                continue
            now = time.monotonic()
            self.last_bytes_at = now
            if self.video_at is None:
                self.video_at = now
                log.info("live: %s streaming %.1f s after the request", self.camera_id, now - self.created)
                self._set("streaming")
            self.fanout.put(packets)

    async def _watch(self) -> tuple[str, bool]:
        """The session's clock: stop requests, B20 timeouts, the cap, the linger. Returns (reason, failed)."""
        next_state = time.monotonic() + STATE_EVERY_S
        while True:
            with contextlib.suppress(TimeoutError):
                await asyncio.wait_for(self._stop.wait(), 0.5)
            now = time.monotonic()
            if self._stop.is_set():
                return self.stop_reason or "stopped", False
            assert self.opened_at is not None
            if self.video_at is None and now - self.opened_at > FIRST_VIDEO_S:
                return "no_video", True
            if self.last_bytes_at is not None and now - self.last_bytes_at > STALL_S:
                return "stalled", False
            if now - self.opened_at >= self.cap_s:
                return "cap", False
            if not self.viewers and now > self.hold_until:
                # B23: linger after the last viewer left (or after the hold, if nobody ever came).
                since = max(self.empty_since or self.hold_until, self.hold_until)
                if now - since >= self.linger_s:
                    return "stopped", False
            if now >= next_state:
                next_state = now + STATE_EVERY_S
                self._announce()


class LiveManager:
    def __init__(self, hub: Hub) -> None:
        self.hub = hub
        self.sessions: dict[str, LiveSession] = {}  # by sid, while alive
        self.recent: dict[str, LiveSession] = {}  # ended sessions, for late sockets (last 20)
        self.not_before: dict[str, tuple[float, int, str]] = {}  # camera -> (until, status, reason)
        self.opens: dict[str, deque[float]] = {}
        self.specs: dict[tuple[str, str], VideoSpec] = {}  # (sid, display) -> what POST /live asked for
        self._lock = asyncio.Lock()
        self._stopping = False
        self.started_total = 0
        self.failed_total = 0

    def cfg(self):
        return self.hub.config.doc.system.live

    def session(self, sid: str) -> LiveSession | None:
        return self.sessions.get(sid) or self.recent.get(sid)

    def active(self) -> list[LiveSession]:
        return [s for s in self.sessions.values() if s.alive]

    def describe(self) -> dict[str, Any]:
        return {
            "active": [
                {"sid": s.sid, "camera": s.camera_id, "state": s.state, "viewers": len(s.viewers),
                 "remaining_s": s.remaining_s(), "bytes": s.fanout.bytes}
                for s in self.active()
            ],
            "started": self.started_total,
            "failed": self.failed_total,
        }

    async def open(self, camera_id: str) -> LiveSession:
        """Start, or join, the live view of a camera. Raises LiveRefused."""
        async with self._lock:
            if self._stopping:
                raise LiveRefused(503, "hub_stopping", "The hub is restarting")
            doc = self.hub.config.doc
            cam = doc.camera(camera_id)
            if cam is None:
                raise LiveRefused(404, "no_camera", "unknown camera")
            for session in self.active():
                if session.camera_id == camera_id:
                    session.hold()
                    self._consider_recording(session)
                    return session
            if not self.hub.blink.caps.get("live"):
                state = self.hub.blink.state
                reason = {"not_configured": "blink_not_configured", "needs_login": "blink_needs_login"}.get(state, "blink_unreachable")
                raise LiveRefused(503, reason, f"Live view needs Blink, which is {state.replace('_', ' ')}")
            now = time.monotonic()
            until, status, why = self.not_before.get(camera_id, (0.0, 0, ""))
            if now < until:
                wait = int(until - now) + 1
                text = {"live_resting": f"{cam.name} rests for {wait} s after a 5-minute live view",
                        "live_cooldown": f"{cam.name} waits {wait} s after a failed live view (no automatic retries)"}
                raise LiveRefused(status, why, text.get(why, f"Try again in {wait} s"), retry_after_s=wait)
            opens = self.opens.setdefault(camera_id, deque())
            while opens and now - opens[0] > 3600:
                opens.popleft()
            if len(opens) >= self.cfg().opens_per_hour:
                wait = int(3600 - (now - opens[0])) + 1
                raise LiveRefused(429, "too_many_opens", f"{cam.name} has had {len(opens)} live views this hour", retry_after_s=wait)

            # B19: one live view per Sync Module. The network is the first part of the Blink id; a
            # camera not linked yet could be anywhere, so it ends every other session.
            hint = cam.blink_id.split("_", 1)[0] if cam.blink_id else None
            others = [s for s in self.active() if hint is None or s.network is None or s.network == hint]
            for other in others:
                other.request_stop("preempted")
                self.not_before[other.camera_id] = (time.monotonic() + PREEMPTED_COOLDOWN_S, 409, "live_resting")
            for other in others:
                if other.task is not None:
                    with contextlib.suppress(Exception):
                        await asyncio.wait_for(asyncio.shield(other.task), 10)
            if others:
                await asyncio.sleep(PREEMPT_PAUSE_S)

            name = self.hub.blink_name_for(camera_id) or cam.name
            session = LiveSession(self, camera_id, cam.name, name, hint)
            opens.append(time.monotonic())
            self.sessions[session.sid] = session
            self.started_total += 1
            session.task = asyncio.create_task(session.run(), name=f"live-{camera_id}")
            log.info("live: %s requested (%s)", camera_id, session.sid)
            self._consider_recording(session)
            return session

    def _consider_recording(self, session: LiveSession) -> None:
        """A live view that follows a doorbell press is saved as the press's video (live_record.py)."""
        recordings = getattr(self.hub, "recordings", None)
        if recordings is not None:
            try:
                recordings.consider(session)
            except Exception:
                log.exception("live: could not start recording %s", session.camera_id)

    def _session_over(self, session: LiveSession, reason: str, failed: bool) -> None:
        recordings = getattr(self.hub, "recordings", None)
        if recordings is not None:
            try:
                recordings.session_over(session)
            except Exception:
                log.exception("live: could not finish the recording of %s", session.camera_id)
        self.sessions.pop(session.sid, None)
        for key in [k for k in self.specs if k[0] == session.sid]:
            del self.specs[key]
        self.recent[session.sid] = session
        while len(self.recent) > 20:
            self.recent.pop(next(iter(self.recent)))
        now = time.monotonic()
        cfg = self.cfg()
        if failed:
            self.failed_total += 1
            self.not_before[session.camera_id] = (now + FAIL_COOLDOWN_S, 429, "live_cooldown")
            self.hub.events.record_system(
                "live_failed", f"Live view of {session.camera_name} failed: {session.detail or reason}",
                data={"camera": session.camera_id, "reason": reason},
            )
        elif reason == "cap" and cfg.rest_s:
            self.not_before[session.camera_id] = (now + cfg.rest_s, 409, "live_resting")
        log.info("live: %s %s (%s)%s", session.camera_id, "failed" if failed else "ended", reason,
                 f", {session.fanout.bytes // 1024} KiB" if session.fanout.bytes else "")

    async def stop(self) -> None:
        self._stopping = True
        sessions = list(self.sessions.values())
        for session in sessions:
            session.request_stop("hub_stopping")
        tasks = [s.task for s in sessions if s.task is not None]
        if tasks:
            await asyncio.wait(tasks, timeout=10)

    def end(self, sid: str, who: str | None = None) -> None:
        """A viewer said stop (DELETE): no linger. The session ends as soon as nobody else watches.

        ``who`` (the web caller) is not "somebody else": their own picture socket may still be open. A
        stop from one person never cuts off another person (or a display) who is watching.
        """
        session = self.sessions.get(sid)
        if session is None:
            return
        session.linger_s = 0.0
        session.hold_until = 0.0
        others = [v for v in session.viewers.values() if who is not None and v.who != who]
        if len(session.viewers) <= 1 and not others:
            session.request_stop("stopped")


# ---- the sockets ---------------------------------------------------------------------------------


async def _until_disconnect(ws: WebSocket, on_text: Callable[[str], None] | None = None) -> None:
    """Read the socket until the peer goes away; hand text messages to ``on_text``."""
    while True:
        message = await ws.receive()
        if message["type"] == "websocket.disconnect":
            return
        text = message.get("text")
        if text is not None and on_text is not None:
            on_text(text)


async def _close(ws: WebSocket, code: int = 1000, reason: str = "") -> None:
    if ws.application_state == WebSocketState.CONNECTED:
        with contextlib.suppress(Exception):
            await ws.close(code=code, reason=reason)


async def serve_browser(ws: WebSocket, session: LiveSession, who: str) -> None:
    """``WS /api/v1/live/{sid}/ts``: the normalised MPEG-TS, binary only (state comes on /ws)."""
    try:
        viewer = session.join("browser", who)
    except LiveRefused as exc:
        await ws.close(code=1008 if exc.status != 410 else 1000, reason=exc.reason)
        return
    await ws.accept()
    queue = session.fanout.attach()

    async def pump() -> None:
        while (chunk := await queue.get()) is not None:
            await asyncio.wait_for(ws.send_bytes(chunk), 10)

    sender = asyncio.create_task(pump())
    reader = asyncio.create_task(_until_disconnect(ws))
    try:
        await asyncio.wait({sender, reader}, return_when=asyncio.FIRST_COMPLETED)
    finally:
        for task in (sender, reader):
            task.cancel()
        await asyncio.gather(sender, reader, return_exceptions=True)
        session.fanout.detach(queue)
        session.leave(viewer)
        await _close(ws, 1000, session.reason or "ended")


class _DisplayVideo:
    """``WS /api/v1/live/{sid}/video`` for one display: JPEG frames with the credit rule (4.1)."""

    def __init__(self, ws: WebSocket, session: LiveSession, spec: VideoSpec) -> None:
        self.ws, self.session, self.spec = ws, session, spec
        self.wake = asyncio.Event()
        self.texts: deque[str] = deque()
        self.latest: tuple[int, bytes] | None = None
        self.unacked: dict[int, float] = {}
        self.seq = 0
        self.last_text = time.monotonic()
        self.started = time.monotonic()
        self.min_gap = 1.0 / max(1, spec.fps_max)
        self.last_sent = 0.0
        self.closing = False
        self.restart = asyncio.Event()
        self.sent = self.acked = self.too_big = 0

    def on_state(self, snap: dict[str, Any]) -> None:
        self.texts.append(json.dumps(snap, separators=(",", ":")))
        if snap["state"] in ("ended", "error"):
            self.closing = True
        self.wake.set()

    def on_text(self, text: str) -> None:
        try:
            msg = json.loads(text)
        except ValueError:
            return
        if not isinstance(msg, dict):
            return
        if "ack" in msg:
            with contextlib.suppress(TypeError, ValueError):
                if self.unacked.pop(int(msg["ack"]), None) is not None:
                    self.acked += 1
            self.wake.set()
        elif msg.get("t") == "set":
            fps, q = msg.get("fps"), msg.get("q")
            if isinstance(fps, int) and 1 <= fps <= 15:
                self.min_gap = 1.0 / fps
            if isinstance(q, int) and 30 <= q <= 90 and q != self.spec.q:
                self.spec = VideoSpec(**{**self.spec.__dict__, "q": q})
                self.restart.set()  # FFmpeg's quality is fixed per run

    async def encode(self) -> None:
        """FFmpeg runs (restarted when the quality changes); the newest frame replaces the waiting one."""
        while True:
            self.restart.clear()
            queue = self.session.fanout.attach()
            proc = await _spawn(display_video_args(self.session.manager.hub.settings.ffmpeg, self.spec))
            feeder = asyncio.create_task(_feed(queue, proc))
            errors: deque[str] = deque(maxlen=5)
            drain = asyncio.create_task(_drain(proc.stderr, errors))
            splitter = JpegSplitter()
            restart = asyncio.create_task(self.restart.wait())
            try:
                assert proc.stdout is not None
                while True:
                    read = asyncio.create_task(proc.stdout.read(65536))
                    done, _ = await asyncio.wait({read, restart}, return_when=asyncio.FIRST_COMPLETED)
                    if read not in done:
                        read.cancel()
                        break
                    data = read.result()
                    if not data:
                        await asyncio.gather(drain, return_exceptions=True)
                        if self.session.alive and errors:
                            log.warning("live: the display picture stopped: FFmpeg said: %s", " | ".join(errors))
                        return
                    for frame in splitter.push(data):
                        if len(frame) > JPEG_HARD_CAP:
                            self.too_big += 1
                            continue
                        # seq counts every frame made, so a replaced one leaves a gap the display
                        # reads as "the link is too slow" (S4's sender does the same).
                        self.seq = (self.seq + 1) & 0xFFFFFFFF
                        self.latest = (self.seq, frame)
                        self.wake.set()
            finally:
                restart.cancel()
                self.session.fanout.detach(queue)
                for task in (feeder, drain):
                    task.cancel()
                await asyncio.gather(feeder, drain, restart, return_exceptions=True)
                await _stop_process(proc)

    async def send(self) -> None:
        while True:
            with contextlib.suppress(TimeoutError):
                await asyncio.wait_for(self.wake.wait(), 1.0)
            self.wake.clear()
            now = time.monotonic()
            if not self.texts and now - self.last_text >= STATE_EVERY_S:
                # Also while Blink is still answering: the display gives up after 15 s of silence.
                self.texts.append(json.dumps(self.session.snapshot(), separators=(",", ":")))
            while self.texts:
                await self.ws.send_text(self.texts.popleft())
                self.last_text = now
            if self.closing:
                return
            if self.unacked and now - min(self.unacked.values()) > ACK_TIMEOUT_S:
                log.info("live: a display stopped acknowledging frames; dropping it")
                return
            if self.latest is not None and len(self.unacked) < CREDIT:
                if now - self.last_sent < self.min_gap:
                    asyncio.get_running_loop().call_later(self.min_gap - (now - self.last_sent), self.wake.set)
                    continue
                (seq, frame), self.latest = self.latest, None
                head = FRAME_HEADER.pack(b"BJ", 1, 0, seq, int((now - self.started) * 1000) & 0xFFFFFFFF,
                                         self.spec.w, self.spec.h)
                self.unacked[seq] = now
                self.last_sent = now
                await self.ws.send_bytes(head + frame)
                self.sent += 1


async def serve_display_video(ws: WebSocket, session: LiveSession, device_id: str, spec: VideoSpec) -> None:
    try:
        viewer = session.join("display", device_id)
    except LiveRefused as exc:
        # Tell the display why in the message it expects, then close.
        await ws.accept()
        final = session.snapshot()
        if exc.status != 410:  # over: the session's own final state says why; else this refusal does
            final |= {"state": "error", "reason": exc.reason, "detail": exc.detail}
        await ws.send_text(json.dumps(final, separators=(",", ":")))
        await _close(ws, 1000, final["reason"])
        return
    await ws.accept()
    pump = _DisplayVideo(ws, session, spec)
    session.listeners.add(pump.on_state)
    pump.on_state(session.snapshot())
    tasks = [
        asyncio.create_task(pump.send()),
        asyncio.create_task(_until_disconnect(ws, pump.on_text)),
        asyncio.create_task(pump.encode()),
    ]
    try:
        await asyncio.wait(tasks[:2], return_when=asyncio.FIRST_COMPLETED)
    except (WebSocketDisconnect, RuntimeError):
        pass
    finally:
        session.listeners.discard(pump.on_state)
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        session.leave(viewer)
        log.info("live: display %s left %s (%d frames sent, %d acknowledged%s)", device_id, session.camera_id,
                 pump.sent, pump.acked, f", {pump.too_big} over 256 KB dropped" if pump.too_big else "")
        await _close(ws, 1000, session.reason or "ended")


async def serve_display_audio(ws: WebSocket, session: LiveSession) -> None:
    """``WS /api/v1/live/{sid}/audio``: 20 ms PCM frames. Not a viewer of its own: video decides."""
    if not session.alive:
        await ws.close(code=1000, reason=session.reason or "ended")
        return
    await ws.accept()
    queue = session.fanout.attach()
    proc = await _spawn(display_audio_args(session.manager.hub.settings.ffmpeg))
    frames: deque[bytes] = deque(maxlen=AUDIO_QUEUE_FRAMES)  # older frames fall out (3.9)
    ready = asyncio.Event()

    async def read() -> None:
        assert proc.stdout is not None
        seq = 0
        while True:
            try:
                pcm = await proc.stdout.readexactly(AUDIO_FRAME)
            except asyncio.IncompleteReadError:
                return
            seq = (seq + 1) & 0xFFFF
            frames.append(AUDIO_HEADER.pack(1, 0, seq) + pcm)
            ready.set()

    async def send(reader: asyncio.Task) -> None:
        """Until the PCM ends (session over, or a stream without sound) and the last frame is out."""
        while True:
            with contextlib.suppress(TimeoutError):
                await asyncio.wait_for(ready.wait(), 1.0)
            ready.clear()
            while frames:
                await asyncio.wait_for(ws.send_bytes(frames.popleft()), 10)
            if reader.done():
                return

    reader = asyncio.create_task(read())
    tasks = [
        asyncio.create_task(_feed(queue, proc)),
        asyncio.create_task(_drain(proc.stderr)),
        reader,
        asyncio.create_task(send(reader)),
        asyncio.create_task(_until_disconnect(ws)),
    ]
    try:
        await asyncio.wait([tasks[3], tasks[4]], return_when=asyncio.FIRST_COMPLETED)
    finally:
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        session.fanout.detach(queue)
        await _stop_process(proc)
        await _close(ws, 1000, session.reason or "ended")
