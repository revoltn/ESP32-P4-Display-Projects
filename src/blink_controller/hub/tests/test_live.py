"""Live view (live.py) end to end with a stand-in for Blink that plays a real MPEG-TS (H.264 + AAC).

FFmpeg makes the stream once per test run; the hub's own FFmpeg processes (normaliser, display
picture, display sound) run for real.
"""

from __future__ import annotations

import asyncio
import io
import json
import shutil
import struct
import subprocess
from collections.abc import AsyncIterator

import httpx
import pytest
import pytest_asyncio
from PIL import Image
from websockets.asyncio.client import connect
from websockets.exceptions import ConnectionClosed

from blink_hub import live
from blink_hub.blink import BlinkState, BlinkUnavailable, LiveUpstream, NotConfiguredBlink
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import DEVICE_ID, DEVICE_KEY, make_settings

pytestmark = pytest.mark.skipif(shutil.which("ffmpeg") is None, reason="needs ffmpeg on PATH")

DEV = {"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}
PAGE = {"Remote-User": "kim", "Remote-Role": "viewer"}
CAMERAS = [
    {"id": "front", "name": "Front", "blink_name": "Front", "blink_id": "100_camera_1", "order": 0},
    {"id": "door", "name": "Door", "blink_name": "FrontDoor", "type": "doorbell", "blink_id": "100_doorbell_2", "order": 1},
    {"id": "shed", "name": "Shed", "blink_name": "Shed", "blink_id": "200_camera_3", "order": 2},
]


@pytest.fixture(scope="session")
def transport_stream() -> bytes:
    """12 s of 640x360 at 15 fps with a 440 Hz tone, like the camera's stream but small."""
    return subprocess.run(
        ["ffmpeg", "-hide_banner", "-loglevel", "error",
         "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=15",
         "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=16000",
         "-t", "12", "-c:v", "libx264", "-preset", "ultrafast", "-g", "15", "-pix_fmt", "yuv420p",
         "-c:a", "aac", "-ac", "1", "-f", "mpegts", "pipe:1"],
        capture_output=True, check=True,
    ).stdout


class FakeUpstream(LiveUpstream):
    def __init__(self, data: bytes, network: str, pace_s: float) -> None:
        self.network = network
        self.data, self.pace_s = data, pace_s
        self.end = asyncio.Event()
        self.closed = False
        self.fail_with: BlinkUnavailable | None = None

    async def packets(self) -> AsyncIterator[bytes]:
        step = 188 * 40
        for at in range(0, len(self.data), step):
            if self.closed:
                return
            yield self.data[at:at + step]
            await asyncio.sleep(self.pace_s)
        if self.fail_with is not None:
            raise self.fail_with
        await asyncio.Event().wait()  # the relay stays open; the session's clock ends it

    async def ended(self) -> str:
        await self.end.wait()
        return "blink_ended"

    async def close(self) -> None:
        self.closed = True


class FakeLiveBlink(NotConfiguredBlink):
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.opened: list[str] = []
        self.upstreams: list[FakeUpstream] = []
        self.refuse: BlinkUnavailable | None = None
        self.silent = False  # a relay that connects and never sends
        self.pace_s = 0.01
        self.open_delay_s = 0.0  # Blink taking its time to answer the live-view request

    @property
    def state(self) -> BlinkState:
        return "ok"

    @property
    def caps(self) -> dict[str, bool]:
        return {"snapshot": True, "live": True, "talk": False, "arm": False}

    async def live_open(self, camera: str) -> LiveUpstream:
        self.opened.append(camera)
        await asyncio.sleep(self.open_delay_s)
        if self.refuse is not None:
            raise self.refuse
        network = camera.split("_", 1)[0] if camera[:1].isdigit() else "100"
        upstream = FakeUpstream(b"" if self.silent else self.data, network, self.pace_s)
        self.upstreams.append(upstream)
        return upstream


@pytest_asyncio.fixture
async def hub_live(tmp_path, transport_stream):
    blink = FakeLiveBlink(transport_stream)
    servers = HubServers(Hub(make_settings(tmp_path), blink=blink))
    await servers.start()
    hub = servers.hub
    hub.config.patch({"system": {"cameras": CAMERAS}, "webapp": {"trusted_proxies": ["127.0.0.1/32"]}}, if_match=None, actor="test")
    try:
        yield servers, blink
    finally:
        await servers.stop()


def dev_client(servers: HubServers) -> httpx.AsyncClient:
    return httpx.AsyncClient(base_url=f"http://127.0.0.1:{servers.device_port}", headers=DEV, timeout=20)


def web_client(servers: HubServers) -> httpx.AsyncClient:
    return httpx.AsyncClient(base_url=f"http://127.0.0.1:{servers.web_port}", headers=PAGE, timeout=20)


async def recv_until(ws, predicate, timeout: float = 30.0):
    """Messages until ``predicate(message)``; returns (that message, everything before it)."""
    seen = []
    async with asyncio.timeout(timeout):
        while True:
            message = await ws.recv()
            if predicate(message):
                return message, seen
            seen.append(message)


def is_state(message, *states: str) -> bool:
    return isinstance(message, str) and json.loads(message).get("state") in states


# ---- browsers -----------------------------------------------------------------------------------


async def test_a_page_gets_whole_ts_packets_and_the_state_on_its_events_socket(hub_live):
    servers, blink = hub_live
    async with web_client(servers) as web, connect(
        f"ws://127.0.0.1:{servers.web_port}/api/v1/ws", additional_headers=PAGE, proxy=None
    ) as events:
        answer = await web.post("/api/v1/live", json={"camera": "front"})
        assert answer.status_code == 201, answer.text
        body = answer.json()
        assert body["state"] == "starting" and body["camera_name"] == "Front" and body["cap_s"] == 300
        async with connect(f"ws://127.0.0.1:{servers.web_port}{body['ts_ws']}", additional_headers=PAGE, proxy=None) as ts:
            got = b""
            async with asyncio.timeout(30):
                while len(got) < 188 * 200:
                    chunk = await ts.recv()
                    assert isinstance(chunk, bytes) and len(chunk) % 188 == 0 and chunk[0] == 0x47
                    got += chunk
            assert all(got[i] == 0x47 for i in range(0, len(got), 188))
            streaming, _ = await recv_until(events, lambda m: json.loads(m).get("t") == "live" and is_state(m, "streaming"))
            assert json.loads(streaming)["camera"] == "front"
        # The blink client was asked by the camera's Blink id (renames cannot break it).
        assert blink.opened == ["100_camera_1"]

        # The last viewer left: after the linger (8 s by default; 0 here) the session ends, upstream closed.
        servers.hub.live.sessions[body["sid"]].linger_s = 0.0
        ended, _ = await recv_until(events, lambda m: json.loads(m).get("t") == "live" and is_state(m, "ended"), timeout=15)
        assert json.loads(ended)["reason"] == "stopped"
        assert blink.upstreams[0].closed


async def test_a_second_page_joins_the_same_session_without_a_new_blink_request(hub_live):
    servers, blink = hub_live
    async with web_client(servers) as web:
        first = (await web.post("/api/v1/live", json={"camera": "front"})).json()
        second = (await web.post("/api/v1/live", json={"camera": "front"})).json()
        assert first["sid"] == second["sid"]
        assert blink.opened == ["100_camera_1"]
        assert (await web.delete(f"/api/v1/live/{first['sid']}")).status_code == 204



async def test_one_persons_stop_never_cuts_off_another_who_is_watching(hub_live):
    """Security review 2026-11-28: the sid reaches every page on /ws, so DELETE must not end someone else's view."""
    servers, _ = hub_live
    other = {"Remote-User": "vic", "Remote-Role": "viewer"}
    async with web_client(servers) as web:
        body = (await web.post("/api/v1/live", json={"camera": "front"})).json()
        session = servers.hub.live.session(body["sid"])
        async with connect(f"ws://127.0.0.1:{servers.web_port}{body['ts_ws']}", additional_headers=PAGE, proxy=None):
            async with asyncio.timeout(10):
                while not session.viewers:
                    await asyncio.sleep(0.02)
            assert (await web.delete(f"/api/v1/live/{body['sid']}", headers=other)).status_code == 204
            await asyncio.sleep(0.3)
            assert servers.hub.live.session(body["sid"]) is session and session.alive
            assert (await web.delete(f"/api/v1/live/{body['sid']}")).status_code == 204  # the watcher's own stop ends it
            async with asyncio.timeout(10):
                while session.alive:
                    await asyncio.sleep(0.05)

# ---- displays -----------------------------------------------------------------------------------


async def test_a_display_gets_rotated_jpeg_frames_with_the_credit_rule_and_pcm_sound(hub_live):
    servers, _ = hub_live
    async with dev_client(servers) as dev:
        answer = await dev.post("/api/v1/live", json={
            "camera": "front", "video": {"w": 800, "h": 1120, "rot": 90, "fit": "contain", "fps_max": 10, "q": 60},
            "audio": {"rate": 16000},
        })
        assert answer.status_code == 201, answer.text
        body = answer.json()
        base = f"ws://127.0.0.1:{servers.device_port}"
        async with connect(base + body["video_ws"], additional_headers=DEV, proxy=None, max_size=1 << 20) as video, \
                connect(base + body["audio_ws"], additional_headers=DEV, proxy=None) as audio:
            first = json.loads(await asyncio.wait_for(video.recv(), 10))
            assert first["t"] == "live" and first["sid"] == body["sid"] and first["state"] in ("starting", "streaming")

            frame, _ = await recv_until(video, lambda m: isinstance(m, bytes))
            magic, ver, flags, seq, _pts, w, h = live.FRAME_HEADER.unpack(frame[:16])
            assert (magic, ver, flags, w, h) == (b"BJ", 1, 0, 800, 1120)
            picture = Image.open(io.BytesIO(frame[16:]))
            assert picture.format == "JPEG" and picture.size == (800, 1120) and len(frame) - 16 <= live.JPEG_HARD_CAP
            assert picture.layers == 3 and picture.info.get("progressive") is None

            # Without acknowledgements the hub stops after two frames (4.1).
            second, _ = await recv_until(video, lambda m: isinstance(m, bytes))
            with pytest.raises(TimeoutError):
                await recv_until(video, lambda m: isinstance(m, bytes), timeout=1.5)
            await video.send(json.dumps({"ack": seq, "dec_ms": 11}))
            await video.send(json.dumps({"ack": struct.unpack_from("<I", second, 4)[0], "dec_ms": 11}))
            third, _ = await recv_until(video, lambda m: isinstance(m, bytes))
            assert struct.unpack_from("<I", third, 4)[0] > seq

            sound = await asyncio.wait_for(audio.recv(), 15)
            assert isinstance(sound, bytes) and len(sound) == 4 + live.AUDIO_FRAME
            kind, _flags, _aseq = live.AUDIO_HEADER.unpack(sound[:4])
            assert kind == 1

            assert (await dev.delete(f"/api/v1/live/{body['sid']}")).status_code == 204
            ended, _ = await recv_until(video, lambda m: is_state(m, "ended"), timeout=15)
            assert json.loads(ended)["reason"] == "stopped"


async def test_a_display_hears_from_the_hub_every_5_s_even_while_blink_is_slow(hub_live):
    servers, blink = hub_live
    blink.open_delay_s = 11.0
    async with dev_client(servers) as dev:
        body = (await dev.post("/api/v1/live", json={"camera": "front"})).json()
        async with connect(f"ws://127.0.0.1:{servers.device_port}{body['video_ws']}", additional_headers=DEV,
                           proxy=None, max_size=1 << 20) as video:
            states = []
            async with asyncio.timeout(10.5):
                while len(states) < 3:
                    states.append(json.loads(await video.recv())["state"])
            assert states == ["starting"] * 3  # at once, then every 5 s: the display's 15 s timer never fires


async def test_opening_another_camera_on_the_same_sync_module_preempts_the_first(hub_live):
    servers, blink = hub_live
    async with dev_client(servers) as dev:
        front = (await dev.post("/api/v1/live", json={"camera": "front"})).json()
        base = f"ws://127.0.0.1:{servers.device_port}"
        async with connect(base + front["video_ws"], additional_headers=DEV, proxy=None, max_size=1 << 20) as video:
            await recv_until(video, lambda m: is_state(m, "streaming"))
            shed = await dev.post("/api/v1/live", json={"camera": "shed"})  # another Sync Module: both run
            assert shed.status_code == 201
            door = await dev.post("/api/v1/live", json={"camera": "door"})  # same Sync Module as front
            assert door.status_code == 201
            ended, _ = await recv_until(video, lambda m: is_state(m, "ended"))
            assert json.loads(ended)["reason"] == "preempted"
        assert blink.opened == ["100_camera_1", "200_camera_3", "100_doorbell_2"]
        again = await dev.post("/api/v1/live", json={"camera": "front"})
        assert again.status_code == 409 and again.json()["error"] == "live_resting" and again.json()["retry_after_s"] >= 1


async def test_refusals_and_the_cooldown_after_a_failure(hub_live, monkeypatch):
    servers, blink = hub_live
    async with dev_client(servers) as dev:
        assert (await dev.post("/api/v1/live", json={"camera": "nope"})).status_code == 404
        assert (await dev.post("/api/v1/live", json={"camera": "front", "video": {"w": 801}})).status_code == 400

        blink.refuse = BlinkUnavailable("camera_offline", "Blink lists this camera as offline")
        answer = (await dev.post("/api/v1/live", json={"camera": "front"})).json()
        session = servers.hub.live.session(answer["sid"])
        await asyncio.wait_for(session.task, 10)
        assert (session.state, session.reason) == ("error", "camera_offline")

        # B25: no automatic retry, and the camera waits before anyone may try again.
        retry = await dev.post("/api/v1/live", json={"camera": "front"})
        assert retry.status_code == 429 and retry.json()["error"] == "live_cooldown"
        assert 100 <= retry.json()["retry_after_s"] <= 121
        codes = [r["code"] for r in servers.hub.db.all("SELECT code FROM events WHERE kind='system'")]
        assert "live_failed" in codes

        # B20: a relay that connects but never sends video fails after 30 s (shortened here).
        monkeypatch.setattr(live, "FIRST_VIDEO_S", 1.0)
        blink.refuse, blink.silent = None, True
        silent = (await dev.post("/api/v1/live", json={"camera": "door"})).json()
        session = servers.hub.live.session(silent["sid"])
        await asyncio.wait_for(session.task, 15)
        assert (session.state, session.reason) == ("error", "no_video")
        assert blink.upstreams[-1].closed


async def test_the_cap_ends_the_session_and_the_camera_rests(hub_live):
    servers, blink = hub_live
    async with dev_client(servers) as dev:
        body = (await dev.post("/api/v1/live", json={"camera": "front"})).json()
        session = servers.hub.live.session(body["sid"])
        session.cap_s = 2.0
        await asyncio.wait_for(session.task, 15)
        assert (session.state, session.reason) == ("ended", "cap")
        rest = await dev.post("/api/v1/live", json={"camera": "front"})
        assert rest.status_code == 409 and rest.json()["error"] == "live_resting"


async def test_blink_ending_the_command_ends_the_session_and_live_needs_blink(hub_live):
    servers, blink = hub_live
    async with dev_client(servers) as dev:
        body = (await dev.post("/api/v1/live", json={"camera": "front"})).json()
        session = servers.hub.live.session(body["sid"])
        for _ in range(200):
            if blink.upstreams:
                break
            await asyncio.sleep(0.02)
        blink.upstreams[0].end.set()
        await asyncio.wait_for(session.task, 15)
        assert session.reason == "blink_ended"

    servers.hub.blink = NotConfiguredBlink()
    async with dev_client(servers) as dev:
        answer = await dev.post("/api/v1/live", json={"camera": "door"})
        assert answer.status_code == 503 and answer.json()["error"] == "blink_not_configured"


def test_ts_aligner_and_jpeg_splitter():
    aligner = live.TsAligner()
    packets = bytes([0x47]) + bytes(187)
    stream = packets * 5
    assert aligner.push(b"\x00\x01" + stream[:300]) == stream[:188]  # resyncs, keeps whole packets only
    assert aligner.push(stream[300:]) == stream[188:]

    splitter = live.JpegSplitter()
    a, b = b"\xff\xd8AAAA\xff\xd9", b"\xff\xd8BB\xff\xd9"
    assert splitter.push(b"junk" + a + b[:3]) == [a]
    assert splitter.push(b[3:]) == [b]


def test_display_arguments_turn_and_fit_the_picture():
    args = live.display_video_args("ffmpeg", live.VideoSpec(rot=90, fit="cover", q=70))
    vf = args[args.index("-vf") + 1]
    assert "scale=1120:800:force_original_aspect_ratio=increase,crop=1120:800" in vf and "transpose=2" in vf
    assert args[args.index("-q:v") + 1] == "6"
    assert "transpose=1" in live.display_video_args("ffmpeg", live.VideoSpec(rot=270))[args.index("-vf") + 1]
