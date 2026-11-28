"""Talk (talk.py), experimental: browser PCM in, AAC-LC ADTS frames out to the live view's relay.

The relay is a stand-in that records what the hub would send to Blink; the hub's FFmpeg encoder
runs for real.
"""

from __future__ import annotations

import asyncio
import json
import math
import shutil
import struct
import subprocess

import pytest
import pytest_asyncio
from websockets.asyncio.client import connect
from websockets.exceptions import ConnectionClosed

from blink_hub import talk
from blink_hub.blink import BlinkUnavailable, LiveUpstream
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import make_settings
from test_live import CAMERAS, PAGE, FakeLiveBlink, FakeUpstream, recv_until, transport_stream, web_client  # noqa: F401

pytestmark = pytest.mark.skipif(shutil.which("ffmpeg") is None, reason="needs ffmpeg on PATH")

AUDIO_CONFIG = bytes([0x0C, 0xA0, 0, 0, 0x03, 0, 0, 0, 0])


class TalkUpstream(FakeUpstream):
    def __init__(self, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.calls: list[str] = []
        self.frames: list[bytes] = []
        self.answer: bytes | None = AUDIO_CONFIG

    async def talk_start(self, wait_s: float) -> bytes | None:
        self.calls.append("start")
        return self.answer

    async def talk_send(self, adts_frame: bytes) -> None:
        if self.closed:
            raise BlinkUnavailable("talk_unavailable", "the live view is not connected")
        self.calls.append("frame")
        self.frames.append(adts_frame)

    async def talk_stop(self) -> None:
        self.calls.append("stop")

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
            async with asyncio.timeout(15):
                while len(upstream.frames) < 10:
                    await asyncio.sleep(0.05)
            for frame in upstream.frames:
                assert frame[0] == 0xFF and frame[1] & 0xF6 == 0xF0  # ADTS sync
                length = ((frame[3] & 0x03) << 11) | (frame[4] << 3) | (frame[5] >> 5)
                assert length == len(frame)
                assert (frame[2] >> 6) + 1 == 2  # AAC-LC
                assert (frame[2] >> 2) & 0x0F == 8  # 16 kHz
                assert ((frame[2] & 1) << 2 | frame[3] >> 6) == 1  # mono

            await mic.send(json.dumps({"t": "mic", "on": False}))
            await talk_state(mic, "muted")
            assert upstream.calls[0] == "start" and upstream.calls[-1] == "stop"
            sent = len(upstream.frames)
            for frame in tone(25):
                await mic.send(frame)
            await asyncio.sleep(0.5)
            assert len(upstream.frames) == sent  # muted: nothing more goes out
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


def test_adts_splitter_cuts_ffmpeg_output_into_whole_frames():
    pcm = b"".join(tone(50))
    adts = subprocess.run(talk.talk_args("ffmpeg"), input=pcm, capture_output=True, check=True).stdout
    splitter = talk.AdtsSplitter()
    frames = []
    for at in range(0, len(adts), 97):  # odd chunk sizes, as a pipe delivers them
        frames += splitter.push(adts[at:at + 97])
    assert len(frames) >= 10 and b"".join(frames) == adts
    assert splitter.push(b"junk" + frames[0]) == [frames[0]]  # resyncs on the next header
