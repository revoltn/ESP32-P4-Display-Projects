"""The live view that follows a doorbell press is saved as the press's video (live_record.py).

Uses test_live's stand-in for Blink (a real MPEG-TS) and the hub's own FFmpeg runs.
"""

from __future__ import annotations

import asyncio
import json
import shutil
import time

import pytest
from websockets.asyncio.client import connect

from blink_hub import ffmpeg, live_record
from blink_hub.hub import Hub

from test_live import PAGE, hub_live, transport_stream, web_client  # noqa: F401

pytestmark = pytest.mark.skipif(shutil.which("ffmpeg") is None, reason="needs ffmpeg on PATH")


def event(hub: Hub, event_id: str) -> dict:
    row = dict(hub.db.one("SELECT * FROM events WHERE id=?", (event_id,)))
    row["data"] = json.loads(row["data"])
    return row


def leftovers(hub: Hub) -> list[str]:
    return sorted(p.name for p in hub.settings.incoming_dir.glob("live~*"))


async def until(check, timeout: float = 40.0) -> None:
    async with asyncio.timeout(timeout):
        while not check():
            await asyncio.sleep(0.05)


async def receive_for(ts, seconds: float) -> None:
    """Read the picture socket for ``seconds`` after its first bytes (the test stream runs out; the relay stays open)."""
    async with asyncio.timeout(30):
        await ts.recv()
    end = time.monotonic() + seconds
    while (left := end - time.monotonic()) > 0:
        try:
            await asyncio.wait_for(ts.recv(), left)
        except TimeoutError:
            return


async def watch(servers, web, camera: str, seconds: float) -> str:
    """Open the live view of ``camera`` as a page does, watch it for a while, stop it. Returns the session id."""
    body = (await web.post("/api/v1/live", json={"camera": camera})).json()
    async with connect(f"ws://127.0.0.1:{servers.web_port}{body['ts_ws']}", additional_headers=PAGE, proxy=None) as ts:
        await receive_for(ts, seconds)
        assert (await web.delete(f"/api/v1/live/{body['sid']}")).status_code == 204
    session = servers.hub.live.session(body["sid"])
    await until(lambda: not session.alive, 15)
    return body["sid"]


async def test_a_live_view_opened_after_a_press_becomes_the_presss_video_and_gives_it_a_picture(hub_live, monkeypatch):  # noqa: F811
    servers, _ = hub_live
    hub = servers.hub
    monkeypatch.setattr(live_record, "FRAME_AFTER_S", 0.3)
    monkeypatch.setattr(live_record, "FRAME_AT_S", 0.2)
    press = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    hub._on_press(press, "door", time.time())  # the snapshot fails here (no Blink sign-in): the press waits for a frame

    async with web_client(servers) as web:
        await watch(servers, web, "door", 2.5)
        await until(lambda: event(hub, press)["clip_id"] is not None)
        await hub.pipeline.drain(60)

        row = event(hub, press)
        clip = dict(hub.db.one("SELECT * FROM clips WHERE id=?", (row["clip_id"],)))
        assert clip["volume"] == "live" and clip["state"] == "complete" and clip["event_id"] == press and clip["camera_id"] == "door"
        assert clip["rel_path"].startswith("clips/door/") and clip["rel_path"].endswith("_live.mp4")
        path = hub.settings.share_dir / clip["rel_path"]
        probe = ffmpeg.probe(hub.settings.ffprobe, path)
        assert probe.ok and probe.codec == "h264" and probe.has_audio and probe.duration_s > 3
        assert "mp4" in probe.container
        assert row["end_ts"] == pytest.approx(clip["start_utc"] + clip["duration_s"])
        assert row["kind"] == "doorbell" and row["thumb"] == 1
        assert row["data"]["recording"]["state"] == "saved" and row["data"]["recording"]["clip"] == clip["id"]
        assert leftovers(hub) == []
        assert hub.db.scalar("SELECT pipeline FROM clips WHERE id=?", (clip["id"],)) in ("done", "failed")
        assert hub.db.scalar("SELECT COUNT(*) FROM stills WHERE event_id=? AND clip_id=?", (press, clip["id"])) >= 1

        # The press's picture came from the live view while it ran, once, and the clip's stills did not replace it.
        pic = row["data"]["picture"]
        assert pic["state"] == "sent" and pic["source"] == "live", pic
        assert hub.media.still(pic["still"]) is not None
        hub.pipeline.enqueue(clip["id"])  # a re-run of the stills keeps it too
        await hub.pipeline.drain(60)
        assert hub.media.still(pic["still"]) is not None
        assert event(hub, press)["data"]["picture"] == pic

        # Every page plays it as the press's clip.
        got = await web.get(f"/api/v1/events/{press}/clip")
        assert got.status_code == 200 and got.content[4:8] == b"ftyp"
        journal = [r["message"] for r in hub.db.all("SELECT message FROM events WHERE code='doorbell_recording'")]
        assert len(journal) == 1 and "saved" in journal[0] and "live view" in journal[0]

        # A second live view inside the window does not record the same press again.
        hub.live.not_before.clear()
        await watch(servers, web, "door", 0.5)
        await asyncio.sleep(0.3)
        assert hub.db.scalar("SELECT COUNT(*) FROM clips") == 1 and leftovers(hub) == []
        assert hub.recordings.counts["started"] == 1


async def test_a_live_view_with_no_press_near_it_is_not_recorded(hub_live):  # noqa: F811
    servers, _ = hub_live
    hub = servers.hub
    old = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time() - 600)  # long ago
    hub.db.execute("UPDATE events SET created_at=ts WHERE id=?", (old,))
    hub.events.record_push_event(camera_id="front", kind="doorbell", ts=time.time())  # another camera
    async with web_client(servers) as web:
        await watch(servers, web, "door", 1.0)
    await asyncio.sleep(0.3)
    assert hub.recordings.counts == {} and hub.recordings.active == {}
    assert hub.db.scalar("SELECT COUNT(*) FROM clips") == 0 and leftovers(hub) == []


async def test_with_the_switch_off_nothing_is_recorded(hub_live):  # noqa: F811
    servers, _ = hub_live
    hub = servers.hub
    hub.config.patch({"system": {"doorbell": {"record_live": False}}}, if_match=None, actor="test")
    press = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    async with web_client(servers) as web:
        await watch(servers, web, "door", 1.0)
    await asyncio.sleep(0.3)
    assert event(hub, press)["clip_id"] is None and "recording" not in event(hub, press)["data"]
    assert hub.db.scalar("SELECT COUNT(*) FROM clips") == 0 and leftovers(hub) == []
    assert not hub.recordings.expected("door")


async def test_a_press_while_the_live_view_is_already_open_is_recorded_from_then(hub_live):  # noqa: F811
    servers, _ = hub_live
    hub = servers.hub
    async with web_client(servers) as web:
        body = (await web.post("/api/v1/live", json={"camera": "door"})).json()
        session = hub.live.session(body["sid"])
        async with connect(f"ws://127.0.0.1:{servers.web_port}{body['ts_ws']}", additional_headers=PAGE, proxy=None) as ts:
            async with asyncio.timeout(30):
                await ts.recv()
            assert hub.recordings.active == {}
            assert hub.recordings.expected("door")  # a snapshot would not be asked for now
            press = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
            hub._on_press(press, "door", time.time())
            assert session.sid in hub.recordings.active
            await receive_for(ts, 1.5)
            assert (await web.delete(f"/api/v1/live/{body['sid']}")).status_code == 204
        await until(lambda: event(hub, press)["clip_id"] is not None)
        await hub.pipeline.drain(60)
    row = event(hub, press)
    clip = dict(hub.db.one("SELECT * FROM clips WHERE id=?", (row["clip_id"],)))
    assert ffmpeg.probe(hub.settings.ffprobe, hub.settings.share_dir / clip["rel_path"]).ok
    assert row["data"]["picture"]["reason"].startswith("live_busy")
    assert leftovers(hub) == []


async def test_a_live_view_that_never_shows_a_picture_leaves_nothing_behind(hub_live):  # noqa: F811
    servers, blink = hub_live
    hub = servers.hub
    blink.silent = True
    press = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    async with web_client(servers) as web:
        body = (await web.post("/api/v1/live", json={"camera": "door"})).json()
        session = hub.live.session(body["sid"])
        await until(lambda: session.sid in hub.recordings.active, 5)
        session.request_stop("stopped")
        await until(lambda: event(hub, press)["data"].get("recording", {}).get("state") == "empty", 15)
    assert event(hub, press)["clip_id"] is None
    assert hub.db.scalar("SELECT COUNT(*) FROM clips") == 0 and leftovers(hub) == []


async def test_a_recording_left_by_a_stopped_hub_is_filed_at_the_next_start(hub_live, transport_stream):  # noqa: F811
    servers, _ = hub_live
    hub = servers.hub
    started = time.time() - 30
    press = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=started - 2)
    left = hub.recordings.part_path("door", press, started)
    left.write_bytes(transport_stream)
    (hub.settings.incoming_dir / "live~door~half.mp4.part").write_bytes(b"half")
    (hub.settings.incoming_dir / "live~nonsense.ts.part").write_bytes(b"x")

    assert hub.recordings.recover() == 1
    await until(lambda: event(hub, press)["clip_id"] is not None)
    await hub.pipeline.drain(60)
    clip = dict(hub.db.one("SELECT * FROM clips WHERE id=?", (event(hub, press)["clip_id"],)))
    assert clip["start_utc"] == pytest.approx(started, abs=0.01) and clip["duration_s"] > 10
    assert leftovers(hub) == []
    assert hub.recordings.recover() == 0


async def test_no_snapshot_is_asked_for_while_a_display_will_open_the_live_view(hub_live, monkeypatch):  # noqa: F811
    servers, blink = hub_live
    hub = servers.hub
    asked: list[str] = []

    async def snapshot(camera: str) -> bytes:
        asked.append(camera)
        raise AssertionError("the snapshot must not be asked for")

    monkeypatch.setattr(blink, "snapshot", snapshot)
    hub.config.patch({"esp_devices": {"display-1": {"live": {"auto_open_doorbell": True}}}}, if_match=None, actor="test")
    assert not hub.recordings.expected("door")  # the display is not online
    monkeypatch.setattr(hub.devices, "is_online", lambda device_id, now=None: device_id == "display-1")
    assert hub.recordings.expected("door")

    press = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    hub._on_press(press, "door", time.time())
    await until(lambda: event(hub, press)["data"].get("picture", {}).get("state") == "waiting_clip", 10)
    assert event(hub, press)["data"]["picture"]["reason"].startswith("live_expected")
    assert asked == []
