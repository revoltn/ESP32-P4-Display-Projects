"""Talk (talk.py), experimental: browser PCM in, AAC-LC ADTS frames out to the live view's relay.

The relay is a stand-in that records what the hub would send to Blink; the hub's FFmpeg encoder
runs for real.
"""

from __future__ import annotations

import asyncio
import json
import math
import re
import shutil
import struct
import subprocess
import time
from array import array

import httpx
import pytest
import pytest_asyncio
from websockets.asyncio.client import connect
from websockets.exceptions import ConnectionClosed

from blink_hub import talk
from blink_hub.blink import BlinkUnavailable, LiveUpstream
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import make_settings
from test_live import CAMERAS, FakeLiveBlink, FakeUpstream, recv_until, transport_stream  # noqa: F401

# Talking to a camera needs the family role (kents_plan_v02 2.2; access.py): these pages sign in as family.
PAGE = {"Remote-User": "kim", "Remote-Role": "family"}
VIEWER_PAGE = {"Remote-User": "vic", "Remote-Role": "viewer"}


def web_client(servers: HubServers, headers: dict[str, str] | None = None) -> httpx.AsyncClient:
    return httpx.AsyncClient(base_url=f"http://127.0.0.1:{servers.web_port}", headers=headers or PAGE, timeout=20)

pytestmark = pytest.mark.skipif(shutil.which("ffmpeg") is None, reason="needs ffmpeg on PATH")

AUDIO_CONFIG = bytes([0x0C, 0xA0, 0, 0, 0x03, 0, 0, 0, 0])


class TalkUpstream(FakeUpstream):
    def __init__(self, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.calls: list[str] = []
        self.frames: list[bytes] = []
        self.raw: list[bytes] = []  # whole messages from talk.py's variants
        self.answer: bytes | None = AUDIO_CONFIG
        self.control: list[tuple[float, int, bytes]] = []

    def arrive(self, message: bytes) -> None:
        self.control.append((time.monotonic(), message[0], message[:16]))

    async def talk_start(self, wait_s: float) -> bytes | None:
        self.calls.append("start")
        self.arrive(bytes([0x18, 0, 0, 0, 4, 0, 0, 0, 0]))  # the state report a camera sends at once
        return self.answer

    async def talk_send(self, adts_frame: bytes) -> None:
        if self.closed:
            raise BlinkUnavailable("talk_unavailable", "the live view is not connected")
        self.calls.append("frame")
        self.frames.append(adts_frame)

    async def talk_raw(self, message: bytes) -> None:
        if self.closed:
            raise BlinkUnavailable("talk_unavailable", "the live view is not connected")
        self.calls.append(f"raw{message[0]:02x}")
        self.raw.append(message)

    async def talk_stop(self) -> None:
        self.calls.append("stop")

    def talk_observed(self, after: int) -> tuple[int, list[tuple[float, int, bytes]]]:
        return len(self.control), self.control[after:]

    def talk_diagnostics(self) -> dict:
        return {"frames": len(self.frames)}


class TalkBlink(FakeLiveBlink):
    talk = True

    @property
    def caps(self) -> dict[str, bool]:
        return {"snapshot": True, "live": True, "talk": self.talk, "arm": False}

    async def live_open(self, camera: str) -> LiveUpstream:
        self.opened.append(camera)
        upstream = TalkUpstream(self.data, "100", self.pace_s)
        self.upstreams.append(upstream)
        return upstream


@pytest_asyncio.fixture
async def hub_talk(tmp_path, transport_stream):  # noqa: F811
    blink = TalkBlink(transport_stream)
    servers = HubServers(Hub(make_settings(tmp_path), blink=blink))
    await servers.start()
    servers.hub.config.patch({"system": {"cameras": CAMERAS}, "webapp": {"trusted_proxies": ["127.0.0.1/32"]}},
                             if_match=None, actor="test")
    try:
        yield servers, blink
    finally:
        await servers.stop()


def tone(frames: int) -> list[bytes]:
    """20 ms frames of a 440 Hz tone, 16 kHz mono s16le."""
    out, n = [], 0
    for _ in range(frames):
        samples = [int(8000 * math.sin(2 * math.pi * 440 * (n + i) / 16000)) for i in range(320)]
        n += 320
        out.append(struct.pack("<320h", *samples))
    return out


async def talk_state(ws, *states: str, timeout: float = 15.0) -> dict:
    message, _ = await recv_until(ws, lambda m: isinstance(m, str) and json.loads(m).get("state") in states, timeout)
    return json.loads(message)


async def streaming_session(servers, web):
    body = (await web.post("/api/v1/live", json={"camera": "front"})).json()
    session = servers.hub.live.session(body["sid"])
    async with asyncio.timeout(20):
        while session.state != "streaming":
            await asyncio.sleep(0.05)
    return body, session


async def test_nothing_reaches_blink_until_the_mic_is_unmuted_then_adts_frames_flow(hub_talk):
    servers, blink = hub_talk
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        assert body["talk"] is True and body["talk_ws"] == f"/api/v1/live/{body['sid']}/talk"
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            assert (await talk_state(mic, "muted"))["state"] == "muted"
            upstream = blink.upstreams[0]
            for frame in tone(25):  # sound while muted is ignored
                await mic.send(frame)
            await asyncio.sleep(0.5)
            assert upstream.calls == []

            await mic.send(json.dumps({"t": "mic", "on": True}))
            await talk_state(mic, "arming")
            live = await talk_state(mic, "live")
            assert live["camera_answered"] is True
            assert upstream.calls == ["start"]

            # One talker at a time.
            async with connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as second:
                refused = await talk_state(second, "error")
                assert refused["reason"] == "talk_busy" and "kim" in refused["detail"]

            for frame in tone(100):  # 2 s
                await mic.send(frame)
                await asyncio.sleep(0.005)
            def audio() -> list[bytes]:  # the default variant, pts90k: whole relay messages through talk_raw
                return [m[9:] for m in upstream.raw if m[0] == 0x05]

            async with asyncio.timeout(15):
                while len(audio()) < 10:
                    await asyncio.sleep(0.05)
            assert upstream.frames == []
            for frame in audio():
                assert frame[0] == 0xFF and frame[1] & 0xF6 == 0xF0  # ADTS sync
                length = ((frame[3] & 0x03) << 11) | (frame[4] << 3) | (frame[5] >> 5)
                assert length == len(frame)
                assert (frame[2] >> 6) + 1 == 2  # AAC-LC
                assert (frame[2] >> 2) & 0x0F == 8  # 16 kHz
                assert ((frame[2] & 1) << 2 | frame[3] >> 6) == 1  # mono

            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            assert upstream.calls[0] == "start" and upstream.calls[-1] == "stop"
            sent = len(upstream.raw)
            for frame in tone(25):
                await mic.send(frame)
            await asyncio.sleep(0.5)
            assert len(upstream.raw) == sent  # muted: nothing more goes out
        async with asyncio.timeout(5):
            while session.talker is not None:
                await asyncio.sleep(0.05)
        assert upstream.calls.count("stop") == 1  # closing after a mute sends no second stop


async def test_closing_while_live_sends_stop_and_talk_ends_with_the_live_view(hub_talk):
    servers, blink = hub_talk
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None):
            async with connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
                blink.upstreams[0].answer = None  # the camera never answers: the hub sends anyway
                await mic.send(json.dumps({"t": "mic", "on": True}))
                live = await talk_state(mic, "live", timeout=15)
                assert live["camera_answered"] is False
            async with asyncio.timeout(5):
                while session.talker is not None:
                    await asyncio.sleep(0.05)
            assert blink.upstreams[0].calls == ["start", "stop"]

            async with connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
                await talk_state(mic, "muted")
                assert (await web.delete(f"/api/v1/live/{body['sid']}")).status_code == 204
                # The session ends (the page's TS socket is the only other viewer, so give it a moment).
                session.linger_s, session.hold_until = 0.0, 0.0
                session.request_stop("stopped")
                with pytest.raises(ConnectionClosed):  # the hub closes the socket when the live view ends
                    async with asyncio.timeout(15):
                        while True:
                            assert isinstance(await mic.recv(), str)
        await asyncio.wait_for(session.task, 15)


async def test_talk_refused_when_unavailable_and_the_mic_waits_for_the_picture(hub_talk):
    servers, blink = hub_talk
    base = f"ws://127.0.0.1:{servers.web_port}"
    blink.talk = False
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        assert body["talk"] is False
        async with connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            assert (await talk_state(mic, "error"))["reason"] == "talk_unavailable"
        blink.talk = True
        session.state = "starting"  # as if Blink had not sent the picture yet
        async with connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            await talk_state(mic, "muted")
            await mic.send(json.dumps({"t": "mic", "on": True}))
            waiting = await talk_state(mic, "muted")
            assert waiting["reason"] == "not_streaming"
        assert all(u.calls == [] for u in blink.upstreams)


ADMIN = {"Remote-User": "ann", "Remote-Role": "admin"}


def adts_ok(frame: bytes) -> None:
    assert frame[0] == 0xFF and frame[1] & 0xF6 == 0xF0
    assert ((frame[3] & 0x03) << 11) | (frame[4] << 3) | (frame[5] >> 5) == len(frame)
    assert (frame[2] >> 6) + 1 == 2 and (frame[2] >> 2) & 0x0F == 8 and ((frame[2] & 1) << 2 | frame[3] >> 6) == 1


async def talk_until(mic, upstream, frames: int) -> None:
    for frame in tone(frames):
        await mic.send(frame)
        await asyncio.sleep(0.005)


async def test_an_admin_picks_a_variant_per_unmute_and_each_frames_as_its_table_says(hub_talk, caplog):
    servers, blink = hub_talk
    caplog.set_level("INFO", logger="blink_hub.talk")
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        upstream = blink.upstreams[0]
        upstream.arrive(bytes([0x0C, 0xA0, 0, 0, 3, 0, 0, 0, 0]))  # what the camera said at session start
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=ADMIN, proxy=None) as mic:
            first = await talk_state(mic, "muted")
            assert first["variant"] == "pts90k" == talk.DEFAULT_VARIANT  # heard at the doorbell, 2026-11-28
            assert [v["name"] for v in first["variants"]] == list(talk.VARIANTS)
            assert first["variants"][0]["name"] == "pts90k" and "pr1303" in talk.VARIANTS

            # pts90k: 90 kHz timestamps from 0, whole ADTS frames, through talk_raw; no talk_send.
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "pts90k"}))
            assert (await talk_state(mic, "live"))["variant"] == "pts90k"
            await talk_until(mic, upstream, 60)
            async with asyncio.timeout(15):
                while len(upstream.raw) < 6:
                    await asyncio.sleep(0.05)
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            audio = [m for m in upstream.raw if m[0] == 0x05]
            assert upstream.frames == [] and len(audio) >= 6
            for i, message in enumerate(audio):
                assert int.from_bytes(message[1:5], "big") == i * 5760
                assert int.from_bytes(message[5:9], "big") == len(message) - 9
                adts_ok(message[9:])
            assert upstream.calls[0] == "start" and upstream.calls[-1] == "stop"

            # count0 on the next unmute: the counter starts again at 0.
            upstream.raw.clear()
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "count0"}))
            await talk_state(mic, "live")
            await talk_until(mic, upstream, 40)
            async with asyncio.timeout(15):
                while len(upstream.raw) < 4:
                    await asyncio.sleep(0.05)
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            assert [int.from_bytes(m[1:5], "big") for m in upstream.raw] == list(range(len(upstream.raw)))

            # pts90k_cfg and pts90k_stats: their extra messages; pts90k_raw: no ADTS header.
            upstream.raw.clear()
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "pts90k_cfg"}))
            await talk_state(mic, "live")
            assert upstream.raw[0] == bytes([0x0C, 0xA0, 0, 0, 1, 0, 0, 0, 0])
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            upstream.raw.clear()
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "pts90k_stats"}))
            await talk_state(mic, "live")
            async with asyncio.timeout(5):
                while not upstream.raw:
                    await asyncio.sleep(0.02)
            assert upstream.raw[0] == bytes([0x12, 0, 0, 3, 0xE8, 0, 0, 0, 24]) + bytes(24)
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            upstream.raw.clear()
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "pts90k_raw"}))
            await talk_state(mic, "live")
            await talk_until(mic, upstream, 40)
            async with asyncio.timeout(15):
                while not any(m[0] == 0x05 for m in upstream.raw):
                    await asyncio.sleep(0.05)
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            raw = next(m for m in upstream.raw if m[0] == 0x05)
            assert raw[9:11] != b"\xff\xf1" and int.from_bytes(raw[5:9], "big") == len(raw) - 9

            # pr1303 is still there to pick: talk_send, the relay's own numbering, no raw audio.
            upstream.raw.clear()
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "pr1303"}))
            assert (await talk_state(mic, "live"))["variant"] == "pr1303"
            await talk_until(mic, upstream, 40)
            async with asyncio.timeout(15):
                while not upstream.frames:
                    await asyncio.sleep(0.05)
            assert not any(m[0] == 0x05 for m in upstream.raw)
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")

            # An unknown name falls back to the socket's default, pts90k (raw audio from 0, no talk_send).
            upstream.raw.clear()
            sent = len(upstream.frames)
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "nope"}))
            assert (await talk_state(mic, "live"))["variant"] == "pts90k"
            await talk_until(mic, upstream, 40)
            async with asyncio.timeout(15):
                while not any(m[0] == 0x05 for m in upstream.raw):
                    await asyncio.sleep(0.05)
            assert len(upstream.frames) == sent
            assert int.from_bytes(next(m for m in upstream.raw if m[0] == 0x05)[1:5], "big") == 0
        async with asyncio.timeout(5):
            while session.talker is not None:
                await asyncio.sleep(0.05)
    text = caplog.text
    assert "variant pts90k (" in text and "audio message 1 (variant pts90k" in text and "audio message 2" in text
    assert "relay sent 0x0c" in text and "relay sent 0x18" in text  # before the socket, and after start-audio
    assert "the camera answered start-audio" in text and "/s, expected 15.6" in text and "dBFS" in text
    assert "relay control messages while the talk socket was open: 0x0c x1" in text


async def test_a_viewer_cannot_choose_a_variant_and_the_environment_sets_the_default(hub_talk, monkeypatch):
    servers, blink = hub_talk
    base = f"ws://127.0.0.1:{servers.web_port}"
    monkeypatch.setenv(talk.VARIANT_ENV, "count0")
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        upstream = blink.upstreams[0]
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            first = await talk_state(mic, "muted")
            assert "variants" not in first and "variant" not in first
            await mic.send(json.dumps({"t": "mic", "on": True, "variant": "pts90k"}))
            assert (await talk_state(mic, "live"))["variant"] == "count0"
            await talk_until(mic, upstream, 40)
            async with asyncio.timeout(15):
                while len(upstream.raw) < 3:
                    await asyncio.sleep(0.05)
            assert [int.from_bytes(m[1:5], "big") for m in upstream.raw[:3]] == [0, 1, 2]


def test_adts_splitter_cuts_ffmpeg_output_into_whole_frames():
    pcm = b"".join(tone(50))
    adts = subprocess.run(talk.talk_args("ffmpeg"), input=pcm, capture_output=True, check=True).stdout
    splitter = talk.AdtsSplitter()
    frames = []
    for at in range(0, len(adts), 97):  # odd chunk sizes, as a pipe delivers them
        frames += splitter.push(adts[at:at + 97])
    assert len(frames) >= 10 and b"".join(frames) == adts
    assert splitter.push(b"junk" + frames[0]) == [frames[0]]  # resyncs on the next header


# ---- loudness (2026-11-28: heard at the doorbell, but "very quiet") ------------------------------------------

def quiet_tone(frames: int) -> list[bytes]:
    """20 ms frames of 440 Hz at about -29 dBFS rms, as the doorbell try measured the browser microphone."""
    out, n = [], 0
    for _ in range(frames):
        out.append(struct.pack("<320h", *[int(1650 * math.sin(2 * math.pi * 440 * (n + i) / 16000)) for i in range(320)]))
        n += 320
    return out


def decode_rms_peak(adts: bytes) -> tuple[float, int]:
    pcm = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "aac", "-i", "pipe:0",
                          "-f", "s16le", "-ac", "1", "-ar", "16000", "pipe:1"], input=adts, capture_output=True, check=True).stdout
    samples = array("h", pcm)
    if not samples:
        return 0.0, 0
    return math.sqrt(sum(s * s for s in samples) / len(samples)), max(max(samples), -min(samples))


def test_clamp_gain_takes_whole_db_from_0_to_24_and_refuses_what_is_not_a_number():
    assert [talk.clamp_gain(v) for v in (0, 12, 12.4, 12.6, -5, 30, 24.0)] == [0, 12, 12, 13, 0, 24, 24]
    assert [talk.clamp_gain(v) for v in (True, "12", None, float("nan"), float("inf"), [12])] == [None] * 6


def test_the_gain_comes_from_the_unmute_then_the_camera_then_the_environment_then_the_system(monkeypatch):
    from blink_hub.config_models import ConfigDoc

    monkeypatch.delenv(talk.GAIN_ENV, raising=False)
    doc = ConfigDoc.model_validate({"system": {"cameras": [
        {"id": "front", "name": "Front", "talk_gain_db": 6}, {"id": "door", "name": "Door"}]}})
    assert ConfigDoc().system.live.talk_gain_db == 12  # the default for every camera
    assert talk.resolve_gain(doc, "door") == talk.Gain(12, "system")
    assert talk.resolve_gain(doc, "front") == talk.Gain(6, "camera")
    assert talk.resolve_gain(doc, "front", 20) == talk.Gain(20, "unmute")
    assert talk.resolve_gain(doc, "nobody") == talk.Gain(12, "system")  # a camera not in the config

    # The environment, only if set, replaces the system value: never a camera's or an unmute's.
    monkeypatch.setenv(talk.GAIN_ENV, "18")
    assert talk.resolve_gain(doc, "door") == talk.Gain(18, "env")
    assert talk.resolve_gain(doc, "front") == talk.Gain(6, "camera")
    assert talk.resolve_gain(doc, "door", 3) == talk.Gain(3, "unmute")
    monkeypatch.setenv(talk.GAIN_ENV, "99")
    assert talk.resolve_gain(doc, "door") == talk.Gain(24, "env")
    monkeypatch.setenv(talk.GAIN_ENV, "loud")
    assert talk.resolve_gain(doc, "door") == talk.Gain(12, "system")
    monkeypatch.setenv(talk.GAIN_ENV, " ")
    assert talk.resolve_gain(doc, "door") == talk.Gain(12, "system")

    with pytest.raises(ValueError):
        ConfigDoc.model_validate({"system": {"live": {"talk_gain_db": 25}}})
    with pytest.raises(ValueError):
        ConfigDoc.model_validate({"system": {"cameras": [{"id": "front", "name": "Front", "talk_gain_db": -1}]}})


def test_encoder_args_carry_the_filter_with_the_right_makeup():
    variant = talk.VARIANTS["pts90k"]
    assert "-af" not in talk.talk_args("ffmpeg", variant, 0)
    for db, makeup in ((12, "3.98"), (18, "7.94"), (24, "15.85")):
        args = talk.talk_args("ffmpeg", variant, db)
        chain = args[args.index("-af") + 1]
        assert chain == ("highpass=f=120,acompressor=threshold=0.04:ratio=4:attack=5:release=120:"
                         f"makeup={makeup},alimiter=limit=0.9:level=0:attack=5:release=50")
        assert args.index("-af") < args.index("-c:a")  # filter on the input, before the encoder
        assert args[args.index("-aac_pns"):args.index("-aac_pns") + 2] == ["-aac_pns", "0"] and "40k" in args


@pytest.mark.parametrize("db", [0, 12, 24])
def test_the_filter_runs_in_ffmpeg_and_makes_a_quiet_microphone_louder_without_clipping(db):
    pcm = b"".join(quiet_tone(100))  # 2 s
    out = subprocess.run(talk.talk_args("ffmpeg", talk.VARIANTS["pts90k"], db), input=pcm, capture_output=True, check=True)
    assert out.stderr == b""
    frames = talk.AdtsSplitter().push(out.stdout)
    assert len(frames) >= 25
    for frame in frames:
        adts_ok(frame)
    rms, _ = decode_rms_peak(out.stdout)
    level = 20 * math.log10(rms / 32768)
    # In: -29 dBFS rms. 0 dB leaves it; 12 and 24 dB raise it (measured -18.7 and -6.7 after AAC).
    low, high = {0: (-31, -27), 12: (-21, -16), 24: (-9, -4)}[db]
    assert low <= level <= high, level
    # Before the encoder the limiter holds every peak at 0.9 of full scale (its auto level, which would undo
    # that, is off). A loud voice at the top gain is the worst case.
    for amp in (1650, 18000):
        loud = b"".join(struct.pack("<320h", *[int(amp * math.sin(2 * math.pi * 440 * (n * 320 + i) / 16000)) for i in range(320)])
                        for n in range(50))
        filtered = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "s16le", "-ar", "16000", "-ac", "1",
                                   "-i", "pipe:0", *talk.gain_filter(db), "-f", "s16le", "pipe:1"],
                                  input=loud, capture_output=True, check=True).stdout
        samples = array("h", filtered)
        assert max(max(samples), -min(samples)) <= (amp if db == 0 else int(0.9 * 32768) + 1)


class SpawnLog:
    """Every FFmpeg talk.py starts, with its arguments (the encoders still run for real)."""

    def __init__(self, monkeypatch) -> None:
        self.args: list[list[str]] = []
        real = talk._spawn

        async def spawn(args):
            self.args.append(args)
            return await real(args)

        monkeypatch.setattr(talk, "_spawn", spawn)

    def makeups(self) -> list[str]:
        return [a[a.index("-af") + 1].split("makeup=")[1].split(",")[0] if "-af" in a else "none" for a in self.args]


async def wait_for(check, timeout: float = 15.0) -> None:
    async with asyncio.timeout(timeout):
        while not check():
            await asyncio.sleep(0.02)


def first_frame_ms(text: str) -> list[int]:
    return [int(m) for m in re.findall(r"first audio frame (\d+) ms after unmute", text)]


async def test_the_warm_encoder_sends_nothing_to_blink_before_the_unmute_and_audio_flows_soon_after(hub_talk, caplog, monkeypatch):
    servers, blink = hub_talk
    caplog.set_level("INFO", logger="blink_hub.talk")
    monkeypatch.delenv(talk.GAIN_ENV, raising=False)
    spawns = SpawnLog(monkeypatch)
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        upstream = blink.upstreams[0]
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            first = await talk_state(mic, "muted")
            assert not {"gain", "gain_from", "gain_max", "variants"} & set(first)  # a viewer learns nothing of it
            await wait_for(lambda: "encoder warm at socket open" in caplog.text)
            assert spawns.makeups() == ["3.98"]  # system default 12 dB, started before any unmute
            for frame in tone(50):  # a whole second of sound and the warm encoder's output: none of it leaves
                await mic.send(frame)
            await asyncio.sleep(1.0)
            assert upstream.calls == [] and upstream.raw == [] and upstream.frames == []

            timings = []
            for press in range(3):
                await mic.send(json.dumps({"t": "mic", "on": True, "gain": 3}))  # a viewer's gain: ignored
                live = await talk_state(mic, "live")
                assert "gain" not in live
                for frame in tone(25):  # the page sends sound once the hub says live
                    await mic.send(frame)
                    await asyncio.sleep(0.02)
                await wait_for(lambda: len(first_frame_ms(caplog.text)) > press)
                timings.append(first_frame_ms(caplog.text)[press])
                await mic.send(json.dumps({"t": "mic", "on": False}))
                await talk_state(mic, "muted")
                await wait_for(lambda: caplog.text.count("encoder warm for the next unmute") > press)
            assert upstream.calls.count("start") == upstream.calls.count("stop") == 3
    text = caplog.text
    assert "asked for talk loudness 3; only an admin may choose one" in text
    assert text.count("; encoder warm;") == 3 and "encoder started now" not in text  # every unmute met a warm one
    assert "loudness +12 dB from system.live.talk_gain_db" in text
    assert "before the encoder's loudness: +12 dB from system.live.talk_gain_db" in text  # beside the peak/rms
    assert spawns.makeups() == ["3.98"] * 4  # one at open, one after each mute
    # The fake camera answers at once; the rest is the test's 20 ms pacing plus the encoder (62 ms on a PC,
    # 2026-11-28). Above 20 ms: the warm-up silence is not what is counted (or sent) as the first frame.
    print(f"first audio frame after unmute: {timings} ms")
    assert all(20 <= ms < 600 for ms in timings), timings


async def test_no_sound_from_before_a_mute_reaches_the_next_unmute(hub_talk, monkeypatch):
    servers, blink = hub_talk
    monkeypatch.delenv(talk.GAIN_ENV, raising=False)
    servers.hub.config.patch({"system": {"live": {"talk_gain_db": 0}}}, if_match=None, actor="test")  # the plain level
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        upstream = blink.upstreams[0]
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            await talk_state(mic, "muted")
            await mic.send(json.dumps({"t": "mic", "on": True}))
            await talk_state(mic, "live")
            for frame in tone(30):  # loud; the encoder still holds the last of it when the mute comes
                await mic.send(frame)
            await wait_for(lambda: len(upstream.raw) >= 3)
            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            first_press = len(upstream.raw)

            await mic.send(json.dumps({"t": "mic", "on": True}))
            await talk_state(mic, "live")
            for frame in [bytes(640)] * 40:  # silence now
                await mic.send(frame)
                await asyncio.sleep(0.005)
            await wait_for(lambda: len(upstream.raw) >= first_press + 8)
            second = [m for m in upstream.raw[first_press:] if m[0] == 0x05]
            assert int.from_bytes(second[0][1:5], "big") == 0  # timestamps begin again with the fresh encoder
            rms, peak = decode_rms_peak(b"".join(m[9:] for m in second))
            assert peak < 200, (rms, peak)  # nothing of the tone: it went with the old encoder


async def test_an_admin_tries_a_loudness_per_unmute_and_a_saved_camera_value_applies_at_the_next(hub_talk, caplog, monkeypatch):
    servers, blink = hub_talk
    caplog.set_level("INFO", logger="blink_hub.talk")
    monkeypatch.setenv(talk.GAIN_ENV, "18")  # the last-resort override: replaces the system value only
    spawns = SpawnLog(monkeypatch)
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers) as web:
        body, session = await streaming_session(servers, web)
        upstream = blink.upstreams[0]
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=ADMIN, proxy=None) as mic:
            first = await talk_state(mic, "muted")
            assert (first["gain"], first["gain_from"], first["gain_max"]) == (18, "env", 24)

            async def press(message: dict) -> dict:
                warmed = caplog.text.count("encoder warm for the next unmute")
                await mic.send(json.dumps({"t": "mic", "on": True, **message}))
                arming = await talk_state(mic, "arming")
                live = await talk_state(mic, "live")
                assert (arming["gain"], arming["gain_from"]) == (live["gain"], live["gain_from"])
                await talk_until(mic, upstream, 20)
                await mic.send(json.dumps({"t": "mic", "on": False}))
                muted = await talk_state(mic, "muted")
                await wait_for(lambda: caplog.text.count("encoder warm for the next unmute") > warmed)
                return {**live, "muted": muted}

            await wait_for(lambda: len(spawns.args) == 1)
            tried = await press({"gain": 30})  # clamped
            assert (tried["gain"], tried["gain_from"]) == (24, "unmute")
            assert tried["muted"]["gain"] == 18  # the camera's default again, for the next unmute
            await press({"gain": "loud"})  # not a number: the camera's own
            # Kent saves 9 dB for this camera (Settings > Cameras or the talk control): no restart needed.
            cams = [dict(c, talk_gain_db=9) if c["id"] == "front" else c for c in CAMERAS]
            servers.hub.config.patch({"system": {"cameras": cams}}, if_match=None, actor="test")
            saved = await press({})
            assert (saved["gain"], saved["gain_from"]) == (9, "camera")
            # An admin's unmute value still wins over the camera's.
            again = await press({"gain": 12})
            assert (again["gain"], again["gain_from"]) == (12, "unmute")
    text = caplog.text
    assert "talk loudness 30 clamped to 24 dB" in text and "talk loudness 'loud' is not a number" in text
    assert "loudness +24 dB from an admin's choice for this unmute" in text
    assert "loudness +18 dB from BLINK_HUB_TALK_GAIN_DB in the hub's environment" in text
    assert "loudness +9 dB from the camera's talk_gain_db" in text
    assert "encoder started now (other settings (bitrate, PNS or loudness))" in text
    # At open 18 (env). Unmute 24: restart; after it 24 stays warm (an admin trying values sends it again).
    # Unmute 'loud' = the camera's 18: restart; after it 18. Config 9: restart at the unmute; after it 9.
    # Unmute 12: restart; after it 12.
    assert spawns.makeups() == ["7.94", "15.85", "15.85", "7.94", "7.94", "2.82", "2.82", "3.98", "3.98"]


async def test_a_viewer_watches_but_may_not_talk_and_each_talk_is_audited(hub_talk):
    """kents_plan_v02 2.2: talking through a camera acts on the house, so it needs the family role."""
    from websockets.exceptions import InvalidStatus

    servers, _ = hub_talk
    base = f"ws://127.0.0.1:{servers.web_port}"
    async with web_client(servers, VIEWER_PAGE) as web:
        body, _ = await streaming_session(servers, web)
        assert body["talk"] is False  # the page hides the microphone
        with pytest.raises(InvalidStatus) as caught:
            async with connect(base + body["talk_ws"], additional_headers=VIEWER_PAGE, proxy=None):
                pass
        assert caught.value.response.status_code == 403
    async with web_client(servers) as web:
        body, _ = await streaming_session(servers, web)
        assert body["talk"] is True
        async with connect(base + body["ts_ws"], additional_headers=PAGE, proxy=None), \
                connect(base + body["talk_ws"], additional_headers=PAGE, proxy=None) as mic:
            await talk_state(mic, "muted")
    rows = servers.hub.audit.list(action="talk_start")
    assert [(r["user"], r["detail"]["status"], r["detail"].get("refused")) for r in reversed(rows)] == [
        ("vic", 403, "family_required"), ("kim", 101, None)]
    assert all(r["detail"]["camera"] == "front" for r in rows if r["user"] == "kim")
