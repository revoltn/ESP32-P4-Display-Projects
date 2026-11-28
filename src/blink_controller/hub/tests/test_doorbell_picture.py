"""A doorbell press with a picture (plan 5.1): text at once, then the snapshot (or the clip's frame) as one follow-up.

Blink is tests/fake_blink.py on 127.0.0.1 behind the real CloudBlink client; the push child is tests/fake_push_child.py;
the alert target is a stand-in for Apprise that records what it was given. Nothing here leaves the machine.
"""

from __future__ import annotations

import asyncio
import json
import sys
import time
from pathlib import Path
from typing import Any

import pytest
import pytest_asyncio

from blink_hub import push as push_module
from blink_hub.blink_cloud import CloudBlink
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import Running, make_settings
from fake_detector import FakeDetector
from test_blink_cloud import fake, local_client_class, no_outside_network, sign_in  # noqa: F401
from test_push import PRESS, UP, until
from test_webpush import pushsvc, subscribe  # noqa: F401

CHILD = str(Path(__file__).with_name("fake_push_child.py"))
DOOR = {"id": "doorbell", "name": "Doorbell", "type": "doorbell", "blink_id": "45001_doorbell_700001"}
RULE = {"id": "door", "kinds": ["doorbell"], "cooldown_s": {"per_camera": 0}, "title": "Doorbell at {camera}"}


class Sends:
    """The stand-in for Apprise: every send, in order."""

    def __init__(self) -> None:
        self.calls: list[dict[str, Any]] = []

    def __call__(self, url: str, title: str, body: str, attach: Path | None, storage_dir: Path) -> tuple[bool, str]:
        self.calls.append({"url": url, "title": title, "body": body, "attach": attach,
                           "jpeg": attach.read_bytes()[:2] == b"\xff\xd8" if attach else None, "at": time.time()})
        return True, ""


@pytest_asyncio.fixture
async def door_hub(tmp_path, fake, monkeypatch):  # noqa: F811
    monkeypatch.setattr(push_module, "RESTART_DELAY_S", 0.05)
    monkeypatch.setattr("blink_hub.blink_cloud.SNAPSHOT_REREAD_GAP_S", 0.01)
    started: list[HubServers] = []

    async def make(script: list | None = None, *, detector=None, snapshot: bool = True, gap_s: int = 60, signed_in: bool = True) -> tuple[Running, Sends]:
        sends = Sends()
        if script is not None:
            path = tmp_path / "script.json"
            path.write_text(json.dumps(script))
            monkeypatch.setenv("FAKE_PUSH_SCRIPT", str(path))
        holder: dict[str, Hub] = {}
        cloud = CloudBlink(
            tmp_path / "data" / "blink", poll_s=3600, client_class=local_client_class(fake.root), allow_local=True,
            push_gate=lambda: holder["hub"].push_allowed(),
        )
        hub = Hub(
            make_settings(tmp_path, push=script is not None), blink=cloud, detector=detector or FakeDetector(script=lambda i: []),
            notify_options={"send": sends, "retry_delays": (0.1, 0.1, 0.1), "poll_s": 0.05},
            push_command=[sys.executable, CHILD] if script is not None else None,
        )
        holder["hub"] = hub
        servers = HubServers(hub)
        await servers.start()
        started.append(servers)
        running = Running(hub=hub, servers=servers, tmp_path=tmp_path)
        running.trust_proxy()
        hub.secrets.set("alert_loop", "json://127.0.0.1:9/never-used")
        hub.config.patch({"system": {
            "cameras": [DOOR], "alerts": {"max_age_s": 10_000_000},
            "alert_targets": [{"name": "loop", "secret": "alert_loop"}], "alert_rules": [RULE],
            "doorbell": {"snapshot": snapshot}, "snapshots": {"on_request_min_gap_s": gap_s},
        }}, if_match=None, actor="test")
        if signed_in:
            await sign_in(cloud)
        if script is not None:
            hub.config.patch({"system": {"push_events": True}}, if_match=None, actor="test")
        return running, sends

    yield make
    for servers in started:
        await servers.stop()


def picture(hub: Hub, event_id: str) -> dict:
    return json.loads(hub.db.scalar("SELECT data FROM events WHERE id=?", (event_id,))).get("picture") or {}


def deliveries(hub: Hub, event_id: str) -> list[dict]:
    (row,) = hub.db.all("SELECT deliveries FROM alerts WHERE event_id=?", (event_id,))
    return json.loads(row["deliveries"])


def journal(hub: Hub) -> list[str]:
    return [r["message"] for r in hub.db.all("SELECT message FROM events WHERE code='doorbell_picture' ORDER BY created_at")]


async def press(hub: Hub, ts: float, camera: str = "doorbell") -> str:
    """What push.py does with a press: the event, the text alert's rules, then the picture."""
    event_id = hub.events.record_push_event(camera_id=camera, kind="doorbell", ts=ts)
    rules = asyncio.create_task(hub.push._alert_rules(event_id))
    hub.doorbell.on_press(event_id, camera, ts, rules)
    return event_id


async def a_doorbell_clip(running: Running, card) -> dict:
    """The fake card's doorbell clip, filed with no press near it."""
    await running.upload(card, "08-00-00_Doorbell_001")
    await running.hub.pipeline.drain(60)
    return dict(running.hub.db.one("SELECT id, event_id, start_utc FROM clips WHERE camera_id='doorbell'"))


async def run_clip_again(hub: Hub, clip: dict) -> None:
    hub.pipeline.enqueue(clip["id"])
    await hub.pipeline.drain(60)


# ---- success ---------------------------------------------------------------------------------------------------


async def test_a_press_goes_out_as_text_at_once_then_its_snapshot_as_one_picture_follow_up(door_hub, fake):  # noqa: F811
    running, sends = await door_hub([*UP, {"sleep": 1.0}, PRESS])
    hub = running.hub
    web = hub.bus.subscribe("web")
    await until(lambda: hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='doorbell'") == 1, timeout=15)
    event_id = hub.db.scalar("SELECT id FROM events WHERE kind='doorbell'")
    await until(lambda: len(sends.calls) == 2, timeout=15)

    text, pic = sends.calls
    assert text["title"] == "Doorbell at Doorbell" and text["attach"] is None  # (a) never waits for the picture
    assert pic["title"] == "Doorbell at Doorbell - picture" and pic["jpeg"] is True
    assert "Picture for the doorbell press at" in pic["body"] and "a snapshot" in pic["body"]
    assert fake.count("POST", "/doorbells/700001/thumbnail") == 1  # exactly one Blink command

    p = picture(hub, event_id)
    assert p["state"] == "sent" and p["source"] == "snapshot" and 0 <= p["arrived_s"] < 10
    (still,) = hub.db.all("SELECT * FROM stills WHERE event_id=?", (event_id,))
    assert still["source"] == "snapshot" and p["still"] == still["id"]
    assert hub.db.scalar("SELECT thumb FROM events WHERE id=?", (event_id,)) == 1
    assert hub.db.scalar("SELECT latest_still_id FROM cameras WHERE id='doorbell'") == still["id"]
    assert hub.db.scalar("SELECT still_id FROM alerts WHERE event_id=?", (event_id,)) == still["id"]
    await until(lambda: all(d["state"] == "sent" for d in deliveries(hub, event_id)))
    main, follow = deliveries(hub, event_id)
    assert main["target"] == follow["target"] == "loop" and "kind" not in main and follow["kind"] == "picture"
    assert any("snapshot arrived" in line and "sent to 1 target" in line for line in journal(hub))

    got = []
    while not web.queue.empty():
        got.append(json.loads(web.queue.get_nowait()))
    assert {"t": "event_updated", "event": event_id, "change": "stills"} in got
    assert any(m["t"] == "still" and m["camera"] == "doorbell" for m in got)
    # The event page and the display's banner read it like any event picture.
    async with running.web_client() as client:
        body = (await client.get(f"/api/v1/events/{event_id}")).json()
    assert body["thumb_url"] and [s["id"] for s in body["stills"]] == [still["id"]] and body["data"]["picture"]["state"] == "sent"
    async with running.device_client() as dev:
        assert (await dev.get(f"/api/v1/events/{event_id}/still")).status_code == 200


async def test_a_slow_snapshot_never_holds_up_the_text(door_hub, fake):  # noqa: F811
    running, sends = await door_hub()
    hub = running.hub
    fake.snapshot_delay_s = 1.5
    event_id = await press(hub, time.time())
    await until(lambda: len(sends.calls) == 1, timeout=5)
    assert picture(hub, event_id)["state"] == "requested"  # the text went while Blink was still busy
    await until(lambda: len(sends.calls) == 2, timeout=15)
    assert sends.calls[1]["title"].endswith(" - picture")


# ---- refusal and timeout: the clip's frame ----------------------------------------------------------------------------


@pytest.mark.parametrize("why", ["refused", "signed_out", "live_busy"])
async def test_without_a_snapshot_the_clip_that_follows_gives_the_picture(door_hub, fake, card, why):  # noqa: F811
    running, sends = await door_hub(signed_in=why != "signed_out")
    hub = running.hub
    if why == "refused":
        fake.snapshot_status = 409  # "System is busy": the doorbell is recording
    clip = await a_doorbell_clip(running, card)
    if why == "live_busy":
        class Session:  # a live view of the doorbell is open
            camera_id = "doorbell"
        hub.live.active = lambda: [Session()]  # type: ignore[method-assign]
    event_id = await press(hub, clip["start_utc"] - 5)
    await until(lambda: picture(hub, event_id).get("state") == "waiting_clip")
    reason = picture(hub, event_id)["reason"]
    assert reason.startswith({"refused": "refused: blink_refused", "signed_out": "blink_needs_login", "live_busy": "live_busy"}[why])
    await until(lambda: len(sends.calls) == 1)  # the text went out anyway
    assert fake.count("POST", "/thumbnail") == (1 if why == "refused" else 0)

    await run_clip_again(hub, clip)  # the clip that follows the press
    await until(lambda: picture(hub, event_id).get("state") == "sent")
    p = picture(hub, event_id)
    assert p["source"] == "clip" and p["clip_event"] == clip["event_id"]
    clip_data = json.loads(hub.db.scalar("SELECT data FROM events WHERE id=?", (clip["event_id"],)))
    assert clip_data["press_event"] == event_id  # linked both ways
    (still,) = hub.db.all("SELECT * FROM stills WHERE event_id=?", (event_id,))
    assert still["source"] == "clip" and still["clip_id"] == clip["id"]
    own = hub.db.scalar("SELECT rel_path FROM stills WHERE event_id=? AND role='best'", (clip["event_id"],))
    assert still["rel_path"] != own  # a copy: deleting one event never takes the other's picture
    await until(lambda: len(sends.calls) == 2)
    assert sends.calls[1]["title"] == "Doorbell at Doorbell - picture" and "the best frame of the clip" in sends.calls[1]["body"]
    lines = journal(hub)
    assert any("no snapshot" in line for line in lines) and any("used the best frame of the clip" in line for line in lines)
    # the clip itself was filed and analysed as usual
    assert hub.db.scalar("SELECT pipeline FROM clips WHERE id=?", (clip["id"],)) == "done"


async def test_a_timed_out_snapshot_that_arrives_before_the_clip_is_still_used(door_hub, fake):  # noqa: F811
    running, sends = await door_hub()
    hub = running.hub
    hub.doorbell.timeout_override = 0.3
    fake.snapshot_delay_s = 1.5
    event_id = await press(hub, time.time())
    await until(lambda: picture(hub, event_id).get("state") == "waiting_clip")
    assert picture(hub, event_id)["reason"].startswith("timeout")
    await until(lambda: picture(hub, event_id).get("state") == "sent", timeout=15)
    p = picture(hub, event_id)
    assert p["source"] == "snapshot" and p["late"] is True
    await until(lambda: len(sends.calls) == 2)
    assert hub.doorbell.counts["timeout"] == 1 and hub.doorbell.counts["late_used"] == 1


async def test_a_clip_frame_first_and_a_late_snapshot_after_make_one_follow_up_only(door_hub, fake, card):  # noqa: F811
    running, sends = await door_hub()
    hub = running.hub
    clip = await a_doorbell_clip(running, card)
    hub.doorbell.timeout_override = 0.3
    fake.snapshot_delay_s = 2.5
    event_id = await press(hub, clip["start_utc"] - 5)
    await until(lambda: picture(hub, event_id).get("state") == "waiting_clip")
    await run_clip_again(hub, clip)
    await until(lambda: picture(hub, event_id).get("state") == "sent")
    assert picture(hub, event_id)["source"] == "clip"
    # the late snapshot: the camera's latest picture, never a second follow-up
    await until(lambda: hub.db.scalar("SELECT latest_source FROM cameras WHERE id='doorbell'") == "snapshot", timeout=15)
    await asyncio.sleep(0.5)
    await hub.notifier.drain(10)
    assert [c["title"] for c in sends.calls] == ["Doorbell at Doorbell", "Doorbell at Doorbell - picture"]
    assert picture(hub, event_id)["source"] == "clip"
    assert sum(1 for d in deliveries(hub, event_id) if d.get("kind") == "picture") == 1
    # the same clip running through the pipeline again changes nothing either
    await run_clip_again(hub, clip)
    await asyncio.sleep(0.3)
    assert len(sends.calls) == 2


# ---- the gap, the switch --------------------------------------------------------------------------------------------


async def test_a_second_press_inside_the_gap_reuses_the_first_picture(door_hub, fake):  # noqa: F811
    running, sends = await door_hub(gap_s=600)
    hub = running.hub
    first = await press(hub, time.time() - 100)
    await until(lambda: picture(hub, first).get("state") == "sent")
    second = await press(hub, time.time())
    await until(lambda: picture(hub, second).get("state") == "sent")
    assert fake.count("POST", "/thumbnail") == 1  # one Blink command for both
    assert picture(hub, second)["source"] == "reused"
    a = hub.db.one("SELECT id, rel_path FROM stills WHERE event_id=?", (first,))
    b = hub.db.one("SELECT id, rel_path FROM stills WHERE event_id=?", (second,))
    assert a["id"] != b["id"] and a["rel_path"] != b["rel_path"]
    await until(lambda: len(sends.calls) == 4)
    assert [c["title"].endswith(" - picture") for c in sends.calls].count(True) == 2  # one per press


async def test_a_press_while_its_snapshot_is_on_the_way_shares_it(door_hub, fake):  # noqa: F811
    running, sends = await door_hub(gap_s=600)
    hub = running.hub
    fake.snapshot_delay_s = 1.0
    first = await press(hub, time.time() - 1)
    await until(lambda: picture(hub, first).get("state") == "requested")
    second = await press(hub, time.time())
    await until(lambda: picture(hub, second).get("state") == "sent", timeout=15)
    assert picture(hub, second)["source"] == "reused" and picture(hub, first)["source"] == "snapshot"
    assert fake.count("POST", "/thumbnail") == 1


async def test_with_the_switch_off_a_press_is_text_only_and_blink_is_not_asked(door_hub, fake, card):  # noqa: F811
    running, sends = await door_hub(snapshot=False)
    hub = running.hub
    clip = await a_doorbell_clip(running, card)
    event_id = await press(hub, clip["start_utc"] - 5)
    await until(lambda: len(sends.calls) == 1)
    assert picture(hub, event_id) == {"state": "off"}
    await run_clip_again(hub, clip)  # the clip is still linked, but no picture is sent
    assert picture(hub, event_id)["clip_event"] == clip["event_id"]
    await asyncio.sleep(0.3)
    assert len(sends.calls) == 1 and fake.count("POST", "/thumbnail") == 0
    assert hub.db.scalar("SELECT COUNT(*) FROM stills WHERE event_id=?", (event_id,)) == 0


async def test_a_held_back_press_alert_gets_the_picture_in_the_app_but_no_follow_up(door_hub, fake):  # noqa: F811
    running, sends = await door_hub()
    hub = running.hub
    hub.alerts.snooze("all", time.time() + 600, "test")
    event_id = await press(hub, time.time())
    await until(lambda: picture(hub, event_id).get("state") == "sent")
    await asyncio.sleep(0.3)
    assert sends.calls == []
    assert deliveries(hub, event_id) == []
    assert hub.db.scalar("SELECT COUNT(*) FROM stills WHERE event_id=?", (event_id,)) == 1


async def test_a_picture_follow_up_added_while_the_text_is_sending_is_kept(door_hub, fake):  # noqa: F811
    """The notifier rewrites a row's deliveries after a send; a follow-up appended meanwhile must survive."""
    running, sends = await door_hub()
    hub = running.hub

    def slow_send(url, title, body, attach, storage_dir):
        if not title.endswith(" - picture"):
            time.sleep(1.0)  # the text is on its way while the snapshot lands
        return sends(url, title, body, attach, storage_dir)

    hub.notifier._send = slow_send
    event_id = await press(hub, time.time())
    await until(lambda: len(sends.calls) == 2, timeout=15)
    await until(lambda: [(d.get("kind"), d["state"]) for d in deliveries(hub, event_id)] == [(None, "sent"), ("picture", "sent")])
    assert sends.calls[0]["title"] == "Doorbell at Doorbell" and sends.calls[1]["title"].endswith(" - picture")


async def test_the_phone_gets_the_press_and_then_the_same_notification_with_its_picture(door_hub, fake, pushsvc):  # noqa: F811
    running, sends = await door_hub()
    hub = running.hub
    hub.webpush.http_hosts.add("127.0.0.1")  # the fake push service (test_webpush.py) is plain http on loopback
    phone = pushsvc.device("kim")
    await subscribe(running, phone, "kim")
    event_id = await press(hub, time.time())
    await until(lambda: picture(hub, event_id).get("state") == "sent", timeout=15)
    await hub.notifier.drain(10)
    first, then = (phone.decrypt(r["body"]) for r in pushsvc.to(phone))
    assert first["kind"] == then["kind"] == "doorbell" and first["tag"] == then["tag"] == f"event:{event_id}"
    assert "image" not in first and "update" not in first  # the text never waits for the picture
    assert then["update"] is True and then["image"].startswith(f"/api/v1/push/pic/{event_id}?e=")
    async with running.web_client(role=None, user=None) as anon:  # the worker fetches it; it is the press's picture
        got = await anon.get(then["image"])
        assert got.status_code == 200 and got.headers["content-type"] == "image/webp"
