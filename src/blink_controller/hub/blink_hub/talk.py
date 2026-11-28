"""Talk from the browser to a camera, EXPERIMENTAL (technical approach 5.7, FR-WEB-07, FR-LIVE-11).

    browser mic --PCM 16 kHz mono s16le, 20 ms frames--> WS /api/v1/live/{sid}/talk
        --> FFmpeg (AAC-LC, ADTS, 16 kHz mono) --> one ADTS frame per IMMIS audio message
        --> the live view's own relay connection --> the camera's speaker (if Blink plays it)

The uplink framing is blinkpy PR #1303's (code study 3.4): a session command "start audio", the
camera's 9-byte audio-config answer, then audio messages numbered from 100001; "stop audio" on mute.
Nobody has reported hearing audio at a camera with it, so every step is logged with a ``talk:``
prefix for the first real try.

Rules:

- Talk exists only inside a live view a person started, and nothing goes to Blink until that person
  unmutes the microphone; the microphone starts muted.
- One talker per session; a second gets ``talk_busy``.
- Talk ends with the live view (the relay connection is the live view's) and never extends it.

Messages on the socket (text is JSON):

- browser -> hub: ``{"t":"mic","on":true|false}``; binary PCM frames, used only while on.
- hub -> browser: ``{"t":"talk","state":"muted"|"arming"|"live"|"error", "reason", "detail",
  "camera_answered"}``.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import time
from collections import deque
from typing import TYPE_CHECKING, Any

from starlette.websockets import WebSocket

from .blink import BlinkUnavailable
from .live import _close, _drain, _spawn, _stop_process

if TYPE_CHECKING:
    from .live import LiveSession

log = logging.getLogger(__name__)

PCM_RATE = 16000
PCM_FRAME = 640  # 20 ms of 16 kHz mono s16le
MAX_MESSAGE = 64 * 1024
CONFIG_WAIT_S = 5.0  # how long to wait for the camera's audio-config answer before sending anyway
ADTS_MIN = 7


def talk_args(ffmpeg: str) -> list[str]:
    """PCM in, one ADTS AAC-LC frame (1024 samples, 64 ms) out as soon as it is encoded."""
    return [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+nobuffer", "-f", "s16le", "-ar", str(PCM_RATE), "-ac", "1", "-i", "pipe:0",
        "-c:a", "aac", "-profile:a", "aac_low", "-b:a", "32k", "-ar", str(PCM_RATE), "-ac", "1",
        "-flush_packets", "1", "-f", "adts", "pipe:1",
    ]


class AdtsSplitter:
    """Cuts an ADTS byte stream into whole frames (the length is in every frame's header)."""

    def __init__(self) -> None:
        self._buf = bytearray()

    def push(self, data: bytes) -> list[bytes]:
        self._buf += data
        frames: list[bytes] = []
        while len(self._buf) >= ADTS_MIN:
            if not (self._buf[0] == 0xFF and self._buf[1] & 0xF6 == 0xF0):
                start = 1
                while True:
                    start = self._buf.find(b"\xff", start)
                    if start == -1 or start + 1 >= len(self._buf) or self._buf[start + 1] & 0xF6 == 0xF0:
                        break
                    start += 1
                if start == -1:
                    self._buf.clear()
                    return frames
                del self._buf[:start]
                continue
            length = ((self._buf[3] & 0x03) << 11) | (self._buf[4] << 3) | (self._buf[5] >> 5)
            if length < ADTS_MIN:
                del self._buf[:1]
                continue
            if len(self._buf) < length:
                break
            frames.append(bytes(self._buf[:length]))
            del self._buf[:length]
        return frames


class _Talk:
    def __init__(self, ws: WebSocket, session: LiveSession, who: str) -> None:
        self.ws, self.session, self.who = ws, session, who
        self.cam = session.camera_id
        self.on = False  # the user's switch
        self.live = False  # start-audio sent: frames go to the camera
        self.proc: asyncio.subprocess.Process | None = None
        self.tasks: list[asyncio.Task] = []
        self.errors: deque[str] = deque(maxlen=5)
        self.outbox: asyncio.Queue[str | None] = asyncio.Queue()
        self.lock = asyncio.Lock()
        self.pcm_in = self.frames_out = 0
        self.started = time.monotonic()
        self.over = asyncio.Event()
        self.upstream_seen: Any = None  # for the closing log line; the session drops its own at the end

    def say(self, state: str, **extra: Any) -> None:
        self.outbox.put_nowait(json.dumps({"t": "talk", "state": state, **extra}, separators=(",", ":")))

    async def sender(self) -> None:
        while (text := await self.outbox.get()) is not None:
            await asyncio.wait_for(self.ws.send_text(text), 10)

    def on_state(self, snap: dict[str, Any]) -> None:
        if snap["state"] in ("ended", "error"):
            self.over.set()

    async def ensure_encoder(self) -> asyncio.subprocess.Process:
        if self.proc is None or self.proc.returncode is not None:
            self.proc = await _spawn(talk_args(self.session.manager.hub.settings.ffmpeg))
            self.tasks.append(asyncio.create_task(_drain(self.proc.stderr, self.errors)))
            self.tasks.append(asyncio.create_task(self.uplink(self.proc)))
        return self.proc

    async def uplink(self, proc: asyncio.subprocess.Process) -> None:
        """Encoded frames to the camera while live; dropped while muted (encoder leftovers)."""
        assert proc.stdout is not None
        splitter = AdtsSplitter()
        while data := await proc.stdout.read(4096):
            for frame in splitter.push(data):
                upstream = self.session.upstream
                if not self.live or upstream is None:
                    continue
                try:
                    await upstream.talk_send(frame)
                except BlinkUnavailable as exc:
                    log.info("talk: %s: sending audio failed after %d frames: %s", self.cam, self.frames_out, exc)
                    self.live = self.on = False
                    self.say("error", reason=exc.reason, detail=str(exc))
                    continue
                self.frames_out += 1
                if self.frames_out == 1:
                    log.info("talk: %s: first audio frame sent (%d bytes, ADTS header %s)", self.cam, len(frame), frame[:7].hex())
        if self.errors:
            log.info("talk: %s: the encoder stopped: %s", self.cam, " | ".join(self.errors))

    async def mic(self, on: bool) -> None:
        async with self.lock:
            if on == self.on:
                self.say("live" if self.live else "muted")
                return
            if not on:
                self.on = False
                if self.live:
                    self.live = False
                    upstream = self.session.upstream
                    if upstream is not None:
                        await upstream.talk_stop()
                    log.info("talk: %s: %s muted the microphone; stop-audio sent (%d frames so far)", self.cam, self.who, self.frames_out)
                self.say("muted")
                return
            upstream = self.session.upstream
            if self.session.state != "streaming" or upstream is None:
                self.say("muted", reason="not_streaming", detail="Wait for the picture, then unmute")
                return
            self.on = True
            self.upstream_seen = upstream
            self.say("arming")
            await self.ensure_encoder()
            try:
                log.info("talk: %s: %s unmuted the microphone; sending start-audio (session command 3)", self.cam, self.who)
                config = await upstream.talk_start(CONFIG_WAIT_S)
            except BlinkUnavailable as exc:
                log.info("talk: %s: start-audio failed: %s", self.cam, exc)
                self.on = False
                self.say("error", reason=exc.reason, detail=str(exc))
                return
            if config:
                log.info("talk: %s: the camera answered with audio config %s", self.cam, config.hex())
            else:
                log.info("talk: %s: no audio-config message within %.0f s; sending audio anyway (experimental)",
                         self.cam, CONFIG_WAIT_S)
            if not self.on:  # muted while waiting
                await upstream.talk_stop()
                return
            self.live = True
            self.say("live", camera_answered=bool(config))

    async def pcm(self, data: bytes) -> None:
        if not self.live or self.proc is None or self.proc.stdin is None or len(data) % 2:
            return
        self.pcm_in += 1
        try:
            self.proc.stdin.write(data)
            await asyncio.wait_for(self.proc.stdin.drain(), 5)
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            log.info("talk: %s: the encoder stopped taking sound", self.cam)

    async def reader(self) -> None:
        while True:
            message = await self.ws.receive()
            if message["type"] == "websocket.disconnect":
                return
            if (data := message.get("bytes")) is not None:
                if len(data) <= MAX_MESSAGE:
                    await self.pcm(data)
                continue
            text = message.get("text")
            if not text:
                continue
            try:
                msg = json.loads(text)
            except ValueError:
                continue
            if isinstance(msg, dict) and msg.get("t") == "mic" and isinstance(msg.get("on"), bool):
                await self.mic(msg["on"])

    async def finish(self) -> None:
        if self.live:
            self.live = False
            upstream = self.session.upstream
            if upstream is not None:
                await upstream.talk_stop()
        if self.proc is not None and self.proc.stdin is not None:
            with contextlib.suppress(Exception):
                self.proc.stdin.close()
        for task in self.tasks:
            task.cancel()
        await asyncio.gather(*self.tasks, return_exceptions=True)
        await _stop_process(self.proc)


async def serve_talk(ws: WebSocket, session: LiveSession, who: str) -> None:
    """``WS /api/v1/live/{sid}/talk`` (see the module comment)."""
    await ws.accept()

    async def refuse(reason: str, detail: str) -> None:
        with contextlib.suppress(Exception):
            await ws.send_text(json.dumps({"t": "talk", "state": "error", "reason": reason, "detail": detail}, separators=(",", ":")))
        await _close(ws, 1008, reason)

    if not session.alive:
        await refuse("live_over", "This live view has ended")
        return
    if not session.manager.hub.blink.caps.get("talk"):
        await refuse("talk_unavailable", "Talking to cameras is not available now")
        return
    if session.talker is not None:
        await refuse("talk_busy", f"{session.talker} is already talking on this camera")
        return
    session.talker = who
    talk = _Talk(ws, session, who)
    session.listeners.add(talk.on_state)
    talk.say("muted")
    sender = asyncio.create_task(talk.sender())
    reader = asyncio.create_task(talk.reader())
    over = asyncio.create_task(talk.over.wait())
    log.info("talk: %s: %s opened the talk socket (microphone muted)", talk.cam, who)
    try:
        await asyncio.wait({sender, reader, over}, return_when=asyncio.FIRST_COMPLETED)
    finally:
        session.listeners.discard(talk.on_state)
        reader.cancel()
        over.cancel()
        await asyncio.gather(reader, over, return_exceptions=True)
        await talk.finish()
        talk.outbox.put_nowait(None)
        with contextlib.suppress(Exception):
            await asyncio.wait_for(sender, 2)
        sender.cancel()
        await asyncio.gather(sender, return_exceptions=True)
        session.talker = None
        diag = talk.upstream_seen.talk_diagnostics() if talk.upstream_seen is not None else {}
        log.info("talk: %s: %s left after %.0f s: %d PCM frames in, %d audio frames out; relay %s",
                 talk.cam, who, time.monotonic() - talk.started, talk.pcm_in, talk.frames_out,
                 diag or "never armed")
        await _close(ws, 1000, session.reason or "ended")
