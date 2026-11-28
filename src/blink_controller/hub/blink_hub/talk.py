"""Talk from the browser to a camera, EXPERIMENTAL (technical approach 5.7, FR-WEB-07, FR-LIVE-11).

    browser mic --PCM 16 kHz mono s16le, 20 ms frames--> WS /api/v1/live/{sid}/talk
        --> FFmpeg (AAC-LC, ADTS, 16 kHz mono) --> one AAC frame per IMMIS audio message (type 0x05)
        --> the live view's own relay connection --> the camera's speaker (if Blink plays it)

The first try at a doorbell (2026-11-28) with blinkpy PR #1303's framing was silent. What other
projects that people have heard at a camera send, and why, is in docs/talk_uplink_research_v01.md.
The same evening ``pts90k`` was **heard at a Blink Video Doorbell** (the first doorbell anyone has
reported), so it is the default. The uplink still comes in named variants, chosen without a rebuild:

- ``BLINK_HUB_TALK_VARIANT=<name>`` in the hub's environment picks the variant for every talk
  socket (read when a socket opens, so a hub restart picks a new value up); unknown names fall back
  to ``pts90k`` with a warning.
- An admin may override it per unmute: ``{"t":"mic","on":true,"variant":"<name>"}``. The hub offers
  the list in its first ``muted`` message to admins only; a viewer's ``variant`` is ignored (logged).

Loudness: a browser microphone arrives quiet (first doorbell try: peak -5 dBFS, rms -29 dBFS), so the
encoder runs a rumble cut, a 4:1 compressor above -28 dBFS with makeup gain and a limiter
(``gain_filter``). The gain in dB is resolved at every unmute, first match wins:

1. ``"gain"`` on an admin's unmute message (clamped to 0-24, whole dB; a viewer's is ignored, logged);
2. the camera's ``talk_gain_db`` (config, Settings > Cameras; empty = not set);
3. ``BLINK_HUB_TALK_GAIN_DB`` in the hub's environment, only if set: it replaces the system value;
4. ``system.live.talk_gain_db`` (config, default 12).

Config changes apply from the next unmute, without a restart. 0 dB means no filter at all.

The encoder is warm: FFmpeg starts when the talk socket opens, is fed 0.2 s of silence so it is past
probing, and then waits. Nothing it makes is sent while the microphone is muted. Every unmute gets a
clean encoder: the one that carried a press is stopped at the mute and a fresh one is warmed for the
next (so no sound from before a mute can follow the next unmute, and the timestamps and FFmpeg's state
begin together); a change of encoder settings (bitrate, PNS or gain) restarts it at the unmute.

Every variant sends start-audio (session command 0x17, sequence 3, no payload) before audio and
stop-audio (0x17, sequence 4) on mute, waits for a fresh 0x0C or 0x18 from the relay (then sends
anyway), and encodes 1024-sample AAC-LC frames (64 ms) at 16 kHz mono with FFmpeg's native encoder.

+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| variant      | bitrate | PNS          | audio message sequence field     | payload | extras                       |
+==============+=========+==============+==================================+=========+==============================+
| pts90k       | 40k     | off          | 90 kHz timestamp: 0, 5760, 11520 | ADTS    | waits 1 s. HEARD at a        |
| (default)    |         |              | ... reset at every start-audio   |         | doorbell 2026-11-28          |
+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| pr1303       | 32k     | on (FFmpeg   | relay counter from 100001, never | ADTS    | waits 5 s for an answer.     |
|              |         | default)     | reset (blink_cloud.talk_send)    |         | Silent at the doorbell       |
+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| nopns        | 32k     | off          | as pr1303                        | ADTS    | as pr1303: isolates PNS      |
+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| pts90k_stats | 40k     | off          | as pts90k                        | ADTS    | + latency stats 0x12 (seq    |
|              |         |              |                                  |         | 1000, 24 zero bytes) each 1 s|
+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| count0       | 32k     | off          | frame counter 0, 1, 2 ... reset  | ADTS    | waits 1 s                    |
|              |         |              | at every start-audio             |         |                              |
+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| pts90k_raw   | 40k     | off          | as pts90k                        | raw AAC | ADTS header (7 bytes) cut off|
+--------------+---------+--------------+----------------------------------+---------+------------------------------+
| pts90k_cfg   | 40k     | off          | as pts90k                        | ADTS    | + 0x0C seq 0xA0000001 len 0  |
|              |         |              |                                  |         | right after start-audio      |
+--------------+---------+--------------+----------------------------------+---------+------------------------------+

Sources: pts90k is Teethree89/ha-blink-live-view-proxy ``ptt.py`` (heard on a Mini, a Wired
Floodlight, a ``catalina`` and an ``xt2``; PNS off was the fix) and BlinkBridge ``speaker.py`` (heard
on a Mini); count0 is zperkd/blink-plus and skornehl/ha-blink-plus (heard on a Mini). pts90k is also
the only one heard at a doorbell (ours, 2026-11-28); the others were not tried there after it played.

Rules:

- Talk exists only inside a live view a person started, and nothing goes to Blink until that person
  unmutes the microphone; the microphone starts muted. The warm encoder is local: what it makes while
  muted is dropped.
- One talker per session; a second gets ``talk_busy``.
- Talk ends with the live view (the relay connection is the live view's) and never extends it.

Messages on the socket (text is JSON):

- browser -> hub: ``{"t":"mic","on":true|false,"variant"?,"gain"?}``; binary PCM frames, used only
  while on.
- hub -> browser: ``{"t":"talk","state":"muted"|"arming"|"live"|"error", "reason", "detail",
  "camera_answered", "variant", "variants", "gain", "gain_from", "gain_max"}``. To admins only:
  ``variants`` (a list of ``{name, summary}``, first message), and ``gain`` / ``gain_from`` (``unmute``,
  ``camera``, ``env`` or ``system``): the camera's default in ``muted`` messages, the value in use in
  ``arming`` and ``live``. A viewer gets no loudness at all: only the hub applies it.

Every step logs a ``talk:`` line: the variant, the loudness and where it came from, the encoder (warm
or restarted, and why), the relay's answer to start-audio, the first audio frame's delay after the
unmute, the first 16 bytes of the first two audio messages, frames per second, the microphone level
(before the boost), every control message the relay sends while the talk socket is open (type, time
since start-audio, first 16 bytes; the first 40 per socket, then counts only) and why the live view
ended.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import math
import os
import time
from array import array
from collections import Counter, deque
from dataclasses import dataclass
from typing import TYPE_CHECKING, Any, Literal

from starlette.websockets import WebSocket

from .blink import BlinkUnavailable
from .config_models import TALK_GAIN_MAX_DB
from .live import _close, _drain, _spawn, _stop_process

if TYPE_CHECKING:
    from .config_models import ConfigDoc
    from .live import LiveSession

log = logging.getLogger(__name__)

PCM_RATE = 16000
PCM_FRAME = 640  # 20 ms of 16 kHz mono s16le
MAX_MESSAGE = 64 * 1024
CONFIG_WAIT_S = 5.0  # pr1303: how long to wait for the camera's answer to start-audio before sending anyway
ADTS_MIN = 7
AAC_FRAME_SAMPLES = 1024
AUDIO_CLOCK = 90_000
PTS_PER_FRAME = AAC_FRAME_SAMPLES * AUDIO_CLOCK // PCM_RATE  # 5760
FRAMES_PER_S = PCM_RATE / AAC_FRAME_SAMPLES  # 15.6
VARIANT_ENV = "BLINK_HUB_TALK_VARIANT"
OBSERVE_EVERY_S = 0.25
OBSERVE_LOG_MAX = 40  # control-message lines per talk socket; after that only counts
STATS_EVERY_S = 1.0
PRIME_BYTES = PCM_RATE * 2 // 5  # 0.2 s of silence: takes a fresh FFmpeg past probing before any sound
PRIME_TIMEOUT_S = 5.0

IMMIS_AUDIO = 0x05
IMMIS_AUDIO_CONFIG = 0x0C
IMMIS_LATENCY_STATS = 0x12


def immis_message(kind: int, sequence: int, payload: bytes = b"") -> bytes:
    """[type u8][sequence u32 BE][payload length u32 BE][payload], as every relay message."""
    return bytes([kind]) + (sequence & 0xFFFFFFFF).to_bytes(4, "big") + len(payload).to_bytes(4, "big") + payload


# blinkpy's send(), skornehl's immis.py: latency stats, sequence 1000, 24 zero bytes (audio and video
# average and max latency, frames presented and dropped), once a second.
LATENCY_STATS = immis_message(IMMIS_LATENCY_STATS, 1000, bytes(24))
# Teethree89 constants.py IMMI_AUDIO_CONFIG_SEQUENCE: "the empty AAC-LC audio config marker seen in
# Blink sessions" (their option ptt_send_audio_config, off by default).
CONFIG_REPLY = immis_message(IMMIS_AUDIO_CONFIG, 0xA0000001)


def adts_payload(frame: bytes) -> bytes:
    """The raw AAC access unit: the ADTS header is 7 bytes, 9 with a CRC."""
    return frame[7 if frame[1] & 0x01 else 9:]


@dataclass(frozen=True)
class Variant:
    name: str
    summary: str
    bitrate: str = "32k"
    pns: bool = True  # FFmpeg's own default
    sequence: Literal["relay", "count", "pts90k"] = "relay"
    adts: bool = True
    config_reply: bool = False
    latency_stats: bool = False
    answer_wait_s: float = 1.0

    def message(self, index: int, frame: bytes) -> bytes:
        """The whole relay message for the ``index``-th frame since start-audio (not for ``relay``)."""
        sequence = index * PTS_PER_FRAME if self.sequence == "pts90k" else index
        return immis_message(IMMIS_AUDIO, sequence, frame if self.adts else adts_payload(frame))


DEFAULT_VARIANT = "pts90k"  # heard at a Blink Video Doorbell, 2026-11-28
VARIANTS: dict[str, Variant] = {v.name: v for v in (
    Variant("pts90k", "Teethree89/BlinkBridge: PNS off, 40k, 90 kHz timestamps from 0, ADTS (heard at the doorbell)",
            bitrate="40k", pns=False, sequence="pts90k"),
    Variant("pr1303", "blinkpy PR #1303: PNS on, sequence 100001+, ADTS (the first, silent, try)",
            answer_wait_s=CONFIG_WAIT_S),
    Variant("nopns", "as pr1303 with FFmpeg's PNS off", pns=False, answer_wait_s=CONFIG_WAIT_S),
    Variant("pts90k_stats", "pts90k plus latency stats (0x12) every second",
            bitrate="40k", pns=False, sequence="pts90k", latency_stats=True),
    Variant("count0", "zperkd/skornehl: PNS off, frame counter from 0, ADTS",
            pns=False, sequence="count"),
    Variant("pts90k_raw", "pts90k with the ADTS header cut off (raw AAC)",
            bitrate="40k", pns=False, sequence="pts90k", adts=False),
    Variant("pts90k_cfg", "pts90k plus 0x0C 0xA0000001 after start-audio",
            bitrate="40k", pns=False, sequence="pts90k", config_reply=True),
)}


def env_variant() -> Variant:
    name = os.environ.get(VARIANT_ENV, "").strip()
    if not name:
        return VARIANTS[DEFAULT_VARIANT]
    if name not in VARIANTS:
        log.warning("talk: %s=%r is not a talk variant (%s); using %s", VARIANT_ENV, name, ", ".join(VARIANTS), DEFAULT_VARIANT)
        return VARIANTS[DEFAULT_VARIANT]
    return VARIANTS[name]


GAIN_ENV = "BLINK_HUB_TALK_GAIN_DB"
GAIN_MAX_DB = TALK_GAIN_MAX_DB
GAIN_SOURCES = {
    "unmute": "an admin's choice for this unmute",
    "camera": "the camera's talk_gain_db",
    "env": f"{GAIN_ENV} in the hub's environment",
    "system": "system.live.talk_gain_db",
}


def clamp_gain(value: Any) -> int | None:
    """A loudness in dB from outside the config (an admin's unmute, the environment): a finite number,
    rounded to whole dB and clamped to 0-24. None when it is not a number at all."""
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        return None
    return int(min(max(round(value), 0), GAIN_MAX_DB))


def env_gain() -> int | None:
    """``BLINK_HUB_TALK_GAIN_DB`` if it is set: a last-resort replacement for the system value."""
    raw = os.environ.get(GAIN_ENV, "").strip()
    if not raw:
        return None
    try:
        return clamp_gain(float(raw))
    except ValueError:
        log.warning("talk: %s=%r is not a number; using the configuration", GAIN_ENV, raw)
        return None


@dataclass(frozen=True)
class Gain:
    db: int
    source: Literal["unmute", "camera", "env", "system"]

    def describe(self) -> str:
        return f"+{self.db} dB from {GAIN_SOURCES[self.source]}" if self.db else f"no boost (0 dB from {GAIN_SOURCES[self.source]})"


def resolve_gain(doc: ConfigDoc, camera_id: str, override: int | None = None) -> Gain:
    """The loudness for one unmute: the admin's override > the camera's value > the environment (if
    set) > the system value."""
    if override is not None:
        return Gain(override, "unmute")
    cam = doc.camera(camera_id)
    if cam is not None and cam.talk_gain_db is not None:
        return Gain(cam.talk_gain_db, "camera")
    env = env_gain()
    if env is not None:
        return Gain(env, "env")
    return Gain(doc.system.live.talk_gain_db, "system")


def gain_filter(db: float) -> list[str]:
    """Speech made louder without clipping: rumble cut, 4:1 compression above -28 dBFS, the boost,
    then a limiter. Plain gain would clip the peaks long before the average is loud enough. The
    limiter's auto level is off: on (FFmpeg's default) it scales the output back up by 1/limit, so the
    peaks reached full scale at 24 dB and the AAC encoder then clipped them (measured 2026-11-28)."""
    if db <= 0:
        return []
    makeup = 10 ** (db / 20)
    return ["-af", f"highpass=f=120,acompressor=threshold=0.04:ratio=4:attack=5:release=120:makeup={makeup:.2f},"
                   "alimiter=limit=0.9:level=0:attack=5:release=50"]


def encoder_key(variant: Variant, gain: Gain) -> tuple[str, bool, int]:
    """What makes two encoders the same: the variant's FFmpeg settings and the loudness."""
    return variant.bitrate, variant.pns, gain.db


def talk_args(ffmpeg: str, variant: Variant | None = None, gain_db: float = 0.0) -> list[str]:
    """PCM in, one ADTS AAC-LC frame (1024 samples, 64 ms) out as soon as it is encoded."""
    variant = variant or VARIANTS[DEFAULT_VARIANT]
    pns = [] if variant.pns else ["-aac_pns", "0"]
    return [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+nobuffer", "-f", "s16le", "-ar", str(PCM_RATE), "-ac", "1", "-i", "pipe:0",
        *gain_filter(gain_db),
        "-c:a", "aac", "-profile:a", "aac_low", *pns, "-b:a", variant.bitrate, "-ar", str(PCM_RATE), "-ac", "1",
        "-flush_packets", "1", "-f", "adts", "pipe:1",
    ]


def dbfs(value: float) -> str:
    return "-inf" if value <= 0 else f"{20 * math.log10(value / 32768):.0f}"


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


class _Press:
    """One unmute: what went out and what came back, for the log line on mute."""

    def __init__(self, variant: Variant, gain: Gain, unmuted: float) -> None:
        self.variant, self.gain = variant, gain
        self.unmuted = unmuted  # the unmute message arrived
        self.started = time.monotonic()  # start-audio sent
        self.live_at: float | None = None
        self.first_ms: float | None = None  # first audio frame sent, after the unmute
        self.frames = 0  # audio messages sent since start-audio (the index of the next one)
        self.first: list[str] = []
        self.peak = 0
        self.squares = 0.0
        self.samples = 0
        self.kinds: Counter[int] = Counter()


class _Talk:
    def __init__(self, ws: WebSocket, session: LiveSession, who: str, admin: bool = False) -> None:
        self.ws, self.session, self.who, self.admin = ws, session, who, admin
        self.cam = session.camera_id
        self.on = False  # the user's switch
        self.live = False  # start-audio sent: frames go to the camera
        self.default = env_variant()
        self.variant = self.default
        self.press: _Press | None = None
        self.last_press: _Press | None = None  # for tests and the next warm encoder's settings
        self.proc: asyncio.subprocess.Process | None = None
        self.proc_key: tuple[str, bool, int] | None = None
        self.proc_dirty = False  # the encoder has had real sound: never reused for another unmute
        self.proc_tasks: list[asyncio.Task] = []
        self.tasks: list[asyncio.Task] = []
        self.stats_task: asyncio.Task | None = None
        self.warm_task: asyncio.Task | None = None  # warms an encoder while muted; awaited, never cancelled
        self.errors: deque[str] = deque(maxlen=5)
        self.outbox: asyncio.Queue[str | None] = asyncio.Queue()
        self.lock = asyncio.Lock()
        self.pcm_in = self.frames_out = 0
        self.started = time.monotonic()
        self.over = asyncio.Event()
        self.upstream_seen: Any = None  # for the closing log line; the session drops its own at the end
        self.seen_mark = 0  # relay control messages already looked at
        self.seen_logged = 0
        self.seen_kinds: Counter[int] = Counter()
        self.seen_first: dict[int, str] = {}
        self.ended_why = ""

    def say(self, state: str, **extra: Any) -> None:
        self.outbox.put_nowait(json.dumps({"t": "talk", "state": state, **extra}, separators=(",", ":")))

    def offer(self) -> dict[str, Any]:
        """What an admin may choose from, in the first message."""
        if not self.admin:
            return {}
        return {"variant": self.default.name,
                "variants": [{"name": v.name, "summary": v.summary} for v in VARIANTS.values()],
                **self.gain_info(self.camera_gain()), "gain_max": GAIN_MAX_DB}

    def camera_gain(self, override: int | None = None) -> Gain:
        return resolve_gain(self.session.manager.hub.config.doc, self.cam, override)

    def gain_info(self, gain: Gain) -> dict[str, Any]:
        """The loudness, for an admin's page only: a viewer needs none (only the hub applies it)."""
        return {"gain": gain.db, "gain_from": gain.source} if self.admin else {}

    async def sender(self) -> None:
        while (text := await self.outbox.get()) is not None:
            await asyncio.wait_for(self.ws.send_text(text), 10)

    def on_state(self, snap: dict[str, Any]) -> None:
        if snap["state"] in ("ended", "error"):
            self.ended_why = f"{snap.get('reason') or '?'}: {snap.get('detail') or ''}".rstrip(": ")
            self.over.set()

    # ---- the relay's side ------------------------------------------------------------------------

    def observe(self) -> None:
        """Log the control messages the relay sent since the last look."""
        upstream = self.session.upstream or self.upstream_seen
        if upstream is None:
            return
        total, fresh = upstream.talk_observed(self.seen_mark)
        self.seen_mark = total
        ref = self.press.started if self.press is not None else self.started
        what = "start-audio" if self.press is not None else "the talk socket opened"
        for at, kind, head in fresh:
            self.seen_kinds[kind] += 1
            self.seen_first.setdefault(kind, head.hex())
            if self.press is not None:
                self.press.kinds[kind] += 1
            if self.seen_logged < OBSERVE_LOG_MAX:
                self.seen_logged += 1
                log.info("talk: %s: relay sent 0x%02x %+.0f ms after %s: %s", self.cam, kind, (at - ref) * 1000, what, head.hex())

    async def observer(self) -> None:
        while True:
            with contextlib.suppress(Exception):
                self.observe()
            await asyncio.sleep(OBSERVE_EVERY_S)

    async def latency_stats(self, upstream: Any) -> None:
        sent = 0
        try:
            while True:
                await upstream.talk_raw(LATENCY_STATS)
                sent += 1
                if sent == 1:
                    log.info("talk: %s: latency stats (0x12) every %.0f s from now: %s", self.cam, STATS_EVERY_S, LATENCY_STATS[:16].hex())
                await asyncio.sleep(STATS_EVERY_S)
        except BlinkUnavailable as exc:
            log.info("talk: %s: latency stats stopped after %d: %s", self.cam, sent, exc)

    # ---- the encoder -----------------------------------------------------------------------------

    async def stop_encoder(self) -> None:
        proc, self.proc, self.proc_key, self.proc_dirty = self.proc, None, None, False
        tasks, self.proc_tasks = self.proc_tasks, []
        if proc is not None and proc.stdin is not None:
            with contextlib.suppress(Exception):
                proc.stdin.close()
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        await _stop_process(proc)

    def encoder_ready(self, key: tuple[str, bool, int]) -> str:
        """Empty when the warm encoder can carry the next unmute as it is; otherwise why not."""
        if self.proc is None:
            return "none was running"
        if self.proc.returncode is not None:
            return "the warm one had stopped"
        if self.proc_dirty:
            return "the last one carried sound"
        if self.proc_key != key:
            return "other settings (bitrate, PNS or loudness)"
        return ""

    async def start_encoder(self, variant: Variant, gain: Gain) -> None:
        """A fresh FFmpeg with this variant's settings and loudness, fed 0.2 s of silence so the first
        real sound meets an encoder that is past probing. What it makes before an unmute is dropped."""
        await self.stop_encoder()
        self.errors.clear()
        spawning = asyncio.ensure_future(_spawn(talk_args(self.session.manager.hub.settings.ffmpeg, variant, gain.db)))
        try:
            proc = await asyncio.shield(spawning)
        except asyncio.CancelledError:  # the socket closed meanwhile: stop the FFmpeg that is starting
            spawning.add_done_callback(
                lambda t: None if t.cancelled() or t.exception() else asyncio.ensure_future(_stop_process(t.result())))
            raise
        self.proc, self.proc_key, self.proc_dirty = proc, encoder_key(variant, gain), False
        primed = asyncio.Event()
        self.proc_tasks = [asyncio.create_task(_drain(proc.stderr, self.errors)),
                           asyncio.create_task(self.uplink(proc, primed))]
        if proc.stdin is not None:
            try:
                proc.stdin.write(bytes(PRIME_BYTES))
                await asyncio.wait_for(proc.stdin.drain(), PRIME_TIMEOUT_S)
                # Its first frames are the silence: wait for them, so they are dropped here and not sent
                # as the first "audio" of the next unmute.
                await asyncio.wait_for(primed.wait(), PRIME_TIMEOUT_S)
            except (BrokenPipeError, ConnectionResetError, TimeoutError):
                log.info("talk: %s: the encoder did not take its warm-up silence", self.cam)

    async def warm(self, variant: Variant, gain: Gain, why: str) -> None:
        """Have a clean encoder waiting (muted: nothing it makes leaves the hub)."""
        started = time.monotonic()
        try:
            await self.start_encoder(variant, gain)
        except OSError as exc:
            log.info("talk: %s: the encoder could not start (%s); it is tried again at the unmute", self.cam, exc)
            return
        log.info("talk: %s: encoder warm %s (%s settings, %s) in %.0f ms", self.cam, why, variant.name,
                 gain.describe(), (time.monotonic() - started) * 1000)

    async def warm_first(self) -> None:
        """At socket open: the default variant and this camera's loudness, unless an unmute came first."""
        async with self.lock:
            if self.proc is None and not self.on:
                await self.warm(self.default, self.camera_gain(), "at socket open")

    async def uplink(self, proc: asyncio.subprocess.Process, primed: asyncio.Event) -> None:
        """Encoded frames to the camera while live; dropped while muted (warm-up silence, leftovers)."""
        assert proc.stdout is not None
        splitter = AdtsSplitter()
        while data := await proc.stdout.read(4096):
            for frame in splitter.push(data):
                primed.set()
                upstream = self.session.upstream
                press = self.press
                if not self.live or upstream is None or press is None or proc is not self.proc:
                    continue
                variant = press.variant
                try:
                    if variant.sequence == "relay":
                        await upstream.talk_send(frame)
                        sequence = upstream.talk_diagnostics().get("last_sequence", 0)
                        message = immis_message(IMMIS_AUDIO, int(sequence or 0), frame)
                    else:
                        message = variant.message(press.frames, frame)
                        await upstream.talk_raw(message)
                except BlinkUnavailable as exc:
                    log.info("talk: %s: sending audio failed after %d frames: %s", self.cam, self.frames_out, exc)
                    self.live = self.on = False
                    self.say("error", reason=exc.reason, detail=str(exc))
                    continue
                self.frames_out += 1
                press.frames += 1
                if press.frames == 1:
                    now = time.monotonic()
                    press.first_ms = (now - press.unmuted) * 1000
                    log.info("talk: %s: first audio frame %.0f ms after unmute (%.0f ms after the mic went live; %d bytes, "
                             "ADTS header %s)", self.cam, press.first_ms, (now - (press.live_at or now)) * 1000,
                             len(frame), frame[:7].hex())
                if press.frames <= 2:
                    log.info("talk: %s: audio message %d (variant %s, %d bytes): %s", self.cam, press.frames,
                             variant.name, len(message), message[:16].hex())
        if self.errors:
            log.info("talk: %s: the encoder stopped: %s", self.cam, " | ".join(self.errors))

    # ---- the user's side -------------------------------------------------------------------------

    def choose(self, requested: Any) -> Variant:
        if requested is None:
            return self.default
        if not self.admin:
            log.info("talk: %s: %s asked for talk variant %r; only an admin may choose one", self.cam, self.who, requested)
            return self.default
        if not isinstance(requested, str) or requested not in VARIANTS:
            log.info("talk: %s: unknown talk variant %r; using %s", self.cam, requested, self.default.name)
            return self.default
        return VARIANTS[requested]

    def choose_gain(self, requested: Any) -> int | None:
        """An admin's loudness for this unmute, clamped; None = the camera's own."""
        if requested is None:
            return None
        if not self.admin:
            log.info("talk: %s: %s asked for talk loudness %r; only an admin may choose one", self.cam, self.who, requested)
            return None
        value = clamp_gain(requested)
        if value is None:
            log.info("talk: %s: talk loudness %r is not a number; using the camera's", self.cam, requested)
        elif value != requested:
            log.info("talk: %s: talk loudness %r clamped to %d dB (0-%d, whole dB)", self.cam, requested, value, GAIN_MAX_DB)
        return value

    def press_summary(self, press: _Press, ending: str) -> None:
        live_s = time.monotonic() - (press.live_at or press.started)
        rms = math.sqrt(press.squares / press.samples) if press.samples else 0.0
        kinds = ", ".join(f"0x{k:02x}: {n}" for k, n in sorted(press.kinds.items())) or "none"
        first = f"{press.first_ms:.0f} ms" if press.first_ms is not None else "never"
        log.info("talk: %s: %s; variant %s: %d frames in %.1f s live (%.1f/s, expected %.1f), first frame %s after unmute; "
                 "microphone peak %s dBFS, rms %s dBFS over %d samples (before the encoder's loudness: %s); "
                 "relay control messages since start-audio: %s",
                 self.cam, ending, press.variant.name, press.frames, live_s, press.frames / live_s if live_s > 0 else 0.0,
                 FRAMES_PER_S, first, dbfs(press.peak), dbfs(rms), press.samples, press.gain.describe(), kinds)

    async def stop_press(self, upstream: Any, ending: str) -> None:
        self.live = False
        if self.stats_task is not None:
            self.stats_task.cancel()
            await asyncio.gather(self.stats_task, return_exceptions=True)
            self.stats_task = None
        if upstream is not None:
            await upstream.talk_stop()
        with contextlib.suppress(Exception):
            self.observe()
        if self.press is not None:
            self.press_summary(self.press, ending)
            self.last_press = self.press
        self.press = None

    def schedule_warm(self) -> None:
        """After a press: a clean encoder for the next unmute, with the settings this one used."""
        last = self.last_press
        variant = last.variant if last is not None else self.default
        gain = last.gain if last is not None else self.camera_gain()
        if last is not None and last.gain.source != "unmute":
            gain = self.camera_gain()  # the config may have changed meanwhile

        async def run() -> None:
            async with self.lock:
                if self.on or (self.proc is not None and not self.encoder_ready(encoder_key(variant, gain))):
                    return
                await self.warm(variant, gain, "for the next unmute")

        self.warm_task = asyncio.create_task(run())

    async def mic(self, on: bool, requested: Any = None, requested_gain: Any = None, at: float | None = None) -> None:
        unmuted = at if at is not None else time.monotonic()
        async with self.lock:
            if on == self.on:
                self.say("live" if self.live else "muted")
                return
            if not on:
                self.on = False
                if self.live or self.press is not None:
                    await self.stop_press(self.session.upstream,
                                          f"{self.who} muted the microphone; stop-audio sent ({self.frames_out} frames so far)")
                self.say("muted", **self.gain_info(self.camera_gain()))
                if self.proc_dirty or self.proc is None:
                    await self.stop_encoder()  # the sound before the mute goes with it
                    self.schedule_warm()
                return
            upstream = self.session.upstream
            if self.session.state != "streaming" or upstream is None:
                self.say("muted", reason="not_streaming", detail="Wait for the picture, then unmute")
                return
            variant = self.choose(requested)
            gain = self.camera_gain(self.choose_gain(requested_gain))
            self.variant = variant
            self.on = True
            self.upstream_seen = upstream
            self.say("arming", variant=variant.name, **self.gain_info(gain))
            why = self.encoder_ready(encoder_key(variant, gain))
            if why:
                ready_at = time.monotonic()
                await self.start_encoder(variant, gain)
                encoder = f"encoder started now ({why}) in {(time.monotonic() - ready_at) * 1000:.0f} ms"
            else:
                encoder = "encoder warm"
            with contextlib.suppress(Exception):
                self.observe()  # anything from before this press is logged against the socket
            self.press = press = _Press(variant, gain, unmuted)
            try:
                log.info("talk: %s: %s unmuted the microphone; variant %s (%s); loudness %s; %s; sending start-audio "
                         "(session command 3)", self.cam, self.who, variant.name, variant.summary, gain.describe(), encoder)
                answer = await upstream.talk_start(variant.answer_wait_s)
            except BlinkUnavailable as exc:
                log.info("talk: %s: start-audio failed: %s", self.cam, exc)
                self.on = False
                self.press = None
                self.say("error", reason=exc.reason, detail=str(exc))
                return
            if answer:
                log.info("talk: %s: the camera answered start-audio after %.0f ms with 0x%02x: %s", self.cam,
                         (time.monotonic() - press.started) * 1000, answer[0], answer.hex())
            else:
                log.info("talk: %s: no fresh 0x0C or 0x18 within %.1f s of start-audio; sending audio anyway (experimental)",
                         self.cam, variant.answer_wait_s)
            if not self.on:  # muted while waiting
                await self.stop_press(upstream, "muted while waiting for the camera; stop-audio sent")
                return
            try:
                if variant.config_reply:
                    await upstream.talk_raw(CONFIG_REPLY)
                    log.info("talk: %s: sent the audio-config marker %s", self.cam, CONFIG_REPLY.hex())
            except BlinkUnavailable as exc:
                log.info("talk: %s: the audio-config marker failed: %s", self.cam, exc)
            if variant.latency_stats:
                self.stats_task = asyncio.create_task(self.latency_stats(upstream))
            press.live_at = time.monotonic()
            self.live = True
            self.say("live", camera_answered=bool(answer), variant=variant.name, **self.gain_info(gain))

    async def pcm(self, data: bytes) -> None:
        if not self.live or self.proc is None or self.proc.stdin is None or len(data) % 2:
            return
        self.pcm_in += 1
        self.proc_dirty = True
        press = self.press
        if press is not None:
            samples = array("h", data)
            if samples:
                press.peak = max(press.peak, max(samples), -min(samples))
                press.squares += float(sum(s * s for s in samples))
                press.samples += len(samples)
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
                await self.mic(msg["on"], msg.get("variant"), msg.get("gain"), at=time.monotonic())

    async def finish(self) -> None:
        if self.live or self.press is not None:
            await self.stop_press(self.session.upstream, "the talk ended while live; stop-audio sent")
        for task in self.tasks:
            task.cancel()
        await asyncio.gather(*self.tasks, return_exceptions=True)
        if self.warm_task is not None:  # not cancelled: it may be spawning FFmpeg, which then could not be stopped
            with contextlib.suppress(Exception):
                await asyncio.wait_for(asyncio.shield(self.warm_task), 15)
        await self.stop_encoder()
        with contextlib.suppress(Exception):
            self.observe()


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
    user = (ws.scope.get("state") or {}).get("user")
    talk = _Talk(ws, session, who, admin=bool(getattr(user, "is_admin", False)))
    session.listeners.add(talk.on_state)
    talk.say("muted", **talk.offer())
    talk.warm_task = asyncio.create_task(talk.warm_first())  # local only: nothing goes to Blink until an unmute
    # The relay's control messages from before this socket (the camera's own at session start) are
    # logged too, with a negative time: they show what this camera announces before any talk.
    talk.tasks.append(asyncio.create_task(talk.observer()))
    sender = asyncio.create_task(talk.sender())
    reader = asyncio.create_task(talk.reader())
    over = asyncio.create_task(talk.over.wait())
    log.info("talk: %s: %s opened the talk socket (microphone muted; variant %s%s; loudness %s)", talk.cam, who,
             talk.default.name, ", may choose another" if talk.admin else "", talk.camera_gain().describe())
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
        seen = ", ".join(f"0x{k:02x} x{n} (first {talk.seen_first[k]})" for k, n in sorted(talk.seen_kinds.items())) or "none"
        log.info("talk: %s: %s left after %.0f s: %d PCM frames in, %d audio frames out; relay %s; relay control messages "
                 "while the talk socket was open: %s; the live view %s",
                 talk.cam, who, time.monotonic() - talk.started, talk.pcm_in, talk.frames_out,
                 diag or "never armed", seen, f"ended ({talk.ended_why})" if talk.ended_why else "is still on")
        await _close(ws, 1000, session.reason or "ended")
