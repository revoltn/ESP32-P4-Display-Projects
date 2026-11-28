"""The health watch (plan 5.2): the pure checks table-driven, then the service in a running hub.

No Blink and no Google: the drive pushes come from tests/fake_push_child.py, Blink is tests/fake_blink.py.
"""

from __future__ import annotations

import asyncio
import json
import time
from pathlib import Path

import pytest

from blink_hub import health
from blink_hub.config import ConfigInvalid
from blink_hub.config_models import HealthCfg
from blink_hub.health import DisplaySnap, Snapshot, decide, overall, run_checks
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import DEVICE_ID, Running
from fake_detector import FakeDetector
from test_blink_cloud import fake, no_outside_network  # noqa: F401
from test_push import MOTION, PRESS, UP, make_push_hub, until  # noqa: F401

NOW = 1_800_000_000.0
CFG = HealthCfg()


def snap(**kw) -> Snapshot:
    base = dict(
        now=NOW, displays=[DisplaySnap("display-1", "Hall", 0.0, None, 1)], camera_names={"door": "Doorbell", "drive": "Driveway"},
        push_on=True, push_state="connected", blink_state="ok", blink_since=NOW - 3600, batteries={"door": "ok"},
        share_total=1000 * 1024**3, share_free=500 * 1024**3, detector_state="ready",
    )
    base.update(kw)
    return Snapshot(**base)


def hall(quiet: float | None = 0.0, card: float | None = None, drops: int | None = 1, name: str = "Hall") -> DisplaySnap:
    return DisplaySnap(name.lower(), name, quiet, card, drops)


# ---- the checks, pure --------------------------------------------------------------------------------------------

CASES = [
    # check, snapshot changes, level, words in the sentence
    ("display_offline", {}, "ok", "is connected"),
    ("display_offline", {"displays": []}, "unknown", "No display is registered"),
    ("display_offline", {"displays": [hall(None)]}, "unknown", "has connected"),
    ("display_offline", {"displays": [hall(300)]}, "ok", "5 min ago"),
    ("display_offline", {"displays": [hall(601)]}, "bad", "Display Hall has not been in touch for 10 min"),
    ("display_offline", {"displays": [hall(4000), hall(0.0, name="Kitchen")]}, "bad", "1 h 6 min"),
    ("drive_removed", {}, "ok", "has not reported"),
    ("drive_removed", {"drive_state": "removed", "drive_at": NOW - 120}, "bad", "removed 2 min ago"),
    ("drive_removed", {"drive_state": "inserted", "drive_source": "push"}, "ok", "reported it inserted"),
    ("drive_removed", {"drive_state": "inserted", "drive_source": "display"}, "ok", "a display saw"),
    ("no_clips", {"push_on": False}, "unknown", "Needs Blink push"),
    ("no_clips", {}, "ok", "No movement was reported in the last 6 h"),
    ("no_clips", {"motion": {"drive": 14}}, "warn", "No clip from Driveway in 6 h although Blink reported movement 14 times"),
    ("no_clips", {"motion": {"drive": 2}}, "ok", "Clips arrived"),  # under min_motion
    ("no_clips", {"motion": {"drive": 14}, "clips": {"drive": 1}}, "ok", "Clips arrived"),
    ("blink_signin", {"blink_state": "not_configured"}, "unknown", "not set up"),
    ("blink_signin", {}, "ok", "signed in"),
    ("blink_signin", {"blink_state": "needs_login", "blink_since": NOW - 600}, "ok", "a problem after 15 min"),
    ("blink_signin", {"blink_state": "needs_login", "blink_since": NOW - 900}, "bad", "needs a new sign-in"),
    ("blink_signin", {"blink_state": "unreachable", "blink_since": NOW - 7200}, "bad", "cannot be reached, for 2 h"),
    ("push", {"push_on": False}, "unknown", "switched off"),
    ("push", {}, "ok", "connected"),
    ("push", {"push_state": "reconnecting", "push_since": NOW - 60}, "ok", "a problem after 15 min"),
    ("push", {"push_state": "error", "push_detail": "HTTP 404", "push_since": NOW - 1000}, "warn", "(HTTP 404)"),
    ("battery", {"batteries": None}, "unknown", "No camera status"),
    ("battery", {}, "ok", "No camera reports"),
    ("battery", {"batteries": {"door": "low", "drive": "low"}}, "warn", "Battery low: Doorbell and Driveway"),
    ("share_space", {"share_total": None}, "unknown", "cannot be read"),
    ("share_space", {}, "ok", "50 % free"),
    ("share_space", {"share_free": 90 * 1024**3}, "warn", "Only 9 % free"),
    ("card_space", {}, "unknown", "No display reports its card's free space yet"),
    ("card_space", {"displays": [hall(card=50_000)]}, "ok", "48.8 GB free"),
    ("card_space", {"displays": [hall(card=1500)]}, "warn", "The card in display Hall has 1.5 GB free"),
    ("detector", {}, "ok", "ready"),
    ("detector", {"detector_state": "unavailable", "detector_reason": "no_model"}, "warn", "model file is missing"),
    ("detector", {"detector_on": False, "detector_state": "unavailable"}, "unknown", "switched off"),
    ("wifi", {"displays": [hall(drops=None)]}, "unknown", "No Wi-Fi figures"),
    ("wifi", {"displays": [hall(drops=10)]}, "ok", "10 Wi-Fi drops"),
    ("wifi", {"displays": [hall(drops=11)]}, "warn", "lost Wi-Fi 11 times"),
]


@pytest.mark.parametrize("check, changes, level, words", CASES, ids=[f"{c[0]}-{c[2]}-{i}" for i, c in enumerate(CASES)])
def test_each_check(check, changes, level, words):
    result = run_checks(snap(**changes), CFG)[check]
    assert result.level == level, result.text
    assert words in result.text
    assert result.text.endswith(".") and len(result.text) <= 200


def test_thresholds_come_from_the_configuration_and_a_check_can_be_switched_off():
    cfg = HealthCfg.model_validate({"display_offline": {"minutes": 2}, "wifi": {"on": False}, "no_clips": {"min_motion": 1, "hours": 2}})
    out = run_checks(snap(displays=[hall(150, drops=99)], motion={"drive": 1}), cfg)
    assert out["display_offline"].level == "bad"
    assert out["wifi"].level == "off" and out["wifi"].text == "Switched off in the configuration."
    assert out["no_clips"].level == "warn" and "in 2 h" in out["no_clips"].text


def test_a_check_that_raises_is_unknown_not_a_crash(monkeypatch):
    def broken(s, c):
        raise ZeroDivisionError

    checks = tuple(health.Check(c.id, c.title, broken) if c.id == "battery" else c for c in health.CHECKS)
    monkeypatch.setattr(health, "CHECKS", checks)
    out = run_checks(snap(), CFG)
    assert out["battery"].level == "unknown" and "ZeroDivisionError" in out["battery"].text
    assert out["detector"].level == "ok"  # the others still ran


@pytest.mark.parametrize(
    "alerted, level, alert",
    [
        ("ok", "ok", False), ("ok", "warn", True), ("ok", "bad", True), ("warn", "bad", True), ("bad", "warn", True),
        ("bad", "bad", False), ("bad", "ok", True), ("warn", "ok", True), ("bad", "unknown", False), ("ok", "off", False),
    ],
)
def test_only_a_change_of_level_alerts(alerted, level, alert):
    assert decide(alerted, level) is alert


def test_the_overall_level_is_the_worst_known_one():
    assert overall(["ok", "unknown", "off"]) == "ok"
    assert overall(["ok", "warn", "unknown"]) == "warn"
    assert overall(["warn", "bad", "ok"]) == "bad"


def test_health_targets_must_exist(tmp_path):
    from blink_hub.config import ConfigStore

    store = ConfigStore(tmp_path / "cfg", default_timezone="Australia/Brisbane")
    store.load()
    with pytest.raises(ConfigInvalid):
        store.patch({"system": {"health": {"targets": ["nope"]}}}, if_match=None, actor="test")
    store.patch({"system": {"alert_targets": [{"name": "phone", "secret": "s"}], "health": {"targets": ["phone"]}}}, if_match=None, actor="test")
    assert store.doc.system.health.targets == ["phone"]


# ---- the service in a running hub -------------------------------------------------------------------------------


class Sends:
    def __init__(self) -> None:
        self.calls: list[tuple[str, str]] = []

    def __call__(self, url, title, body, attach, storage_dir):
        self.calls.append((title, body))
        return True, ""


async def start_hub(settings, **kwargs) -> HubServers:
    servers = HubServers(Hub(settings, **kwargs))
    await servers.start()
    return servers


def with_target(hub: Hub) -> None:
    hub.secrets.set("alert_loop", "json://127.0.0.1:9/never-used")
    hub.config.patch({"system": {"alert_targets": [{"name": "loop", "secret": "alert_loop"}]},
                      "webapp": {"public_url": "https://hub.example.test"}}, if_match=None, actor="test")


def health_rows(hub: Hub) -> list[dict]:
    return [dict(r) for r in hub.db.all("SELECT * FROM alerts WHERE rule_id LIKE 'health:%' ORDER BY id")]


def drain(sub) -> list[dict]:
    out = []
    while not sub.queue.empty():
        out.append(json.loads(sub.queue.get_nowait()))
    return out


async def test_a_change_alerts_once_and_a_restart_does_not_alert_again(settings):
    sends = Sends()
    detector = FakeDetector(unavailable="no_model")
    servers = await start_hub(settings, detector=detector, notify_options={"send": sends, "poll_s": 0.05})
    hub = servers.hub
    try:
        with_target(hub)
        web, dev = hub.bus.subscribe("web"), hub.bus.subscribe("device")
        first = hub.health.evaluate()
        assert ("detector", "warn", "ok") in first
        assert all(level in ("warn", "bad") for _, level, _ in first)  # nothing is announced as ok the first time
        await hub.notifier.drain(10)
        assert ("Health: Object detector", "Health: Object detector: The object detector's model file is missing: clips are not "
                "labelled and rules that need a label do not fire.\nhttps://hub.example.test/system#health") in sends.calls
        (row,) = [r for r in health_rows(hub) if r["rule_id"] == "health:detector"]
        assert row["fired"] == 1 and json.loads(row["deliveries"])[0]["state"] == "sent"
        for sub in (web, dev):
            msgs = [m for m in drain(sub) if m["t"] == "health"]
            assert {"t": "health", "check": "detector", "level": "warn", "was": "ok", "ts": msgs[0]["ts"],
                    "text": "The object detector's model file is missing: clips are not labelled and rules that need a label do not fire."} in msgs
            assert all(len(k) < 24 for m in msgs for k in m)
        # no repeats while it stays
        assert hub.health.evaluate() == []
        n = len(sends.calls)
    finally:
        await servers.stop()

    servers = await start_hub(settings, detector=detector, notify_options={"send": sends, "poll_s": 0.05})
    hub = servers.hub
    try:
        assert hub.health.evaluate() == []  # the announced level survived the restart
        detector.unavailable = None  # the model is back
        assert hub.health.evaluate() == [("detector", "ok", "warn")]
        await hub.notifier.drain(10)
        assert sends.calls[n][0] == "Health: Object detector - recovered"
        assert sends.calls[n][1].startswith("Health: Object detector: Recovered: The object detector is ready.")
        assert len(sends.calls) == n + 1
        codes = [r["code"] for r in hub.db.all("SELECT code FROM events WHERE code LIKE 'health_%'")]
        assert codes.count("health_detector") == 2
    finally:
        await servers.stop()


async def test_snooze_all_holds_a_health_alert_back(running):
    hub = running.hub
    with_target(hub)
    hub.detector = hub.detection.detector = FakeDetector(unavailable="bad_model")
    hub.alerts.snooze("all", time.time() + 600, "test")
    web = hub.bus.subscribe("web")
    assert ("detector", "warn", "ok") in hub.health.evaluate()
    (row,) = [r for r in health_rows(hub) if r["rule_id"] == "health:detector"]
    assert (row["fired"], row["reason"], row["deliveries"]) == (0, "snoozed", "[]")
    assert [m for m in drain(web) if m["t"] == "health"] == []
    assert hub.health.evaluate() == []  # counted as announced: no burst when the snooze ends


async def test_with_alerts_off_the_card_still_shows_but_nothing_is_sent(running):
    hub = running.hub
    running.trust_proxy()
    hub.config.patch({"system": {"health": {"enabled": False}}}, if_match=None, actor="test")
    hub.detector = hub.detection.detector = FakeDetector(unavailable="no_model")
    assert hub.health.evaluate() == []
    assert health_rows(hub) == []
    async with running.web_client(role="viewer") as web:
        body = (await web.get("/api/v1/health")).json()
    assert body["alerts"] is False and body["level"] == "warn"


async def test_get_health_is_typed_and_open_to_every_role(running):
    hub = running.hub
    running.trust_proxy()
    hub.detector = hub.detection.detector = FakeDetector()
    hub.health.evaluate()
    async with running.web_client(role="viewer") as web:
        res = await web.get("/api/v1/health")
    assert res.status_code == 200
    body = res.json()
    assert set(body) == {"level", "alerts", "checked_at", "now", "checks"}
    assert [c["id"] for c in body["checks"]] == [c.id for c in health.CHECKS]
    by_id = {c["id"]: c for c in body["checks"]}
    assert set(by_id["card_space"]) == {"id", "title", "level", "text", "since"}
    assert by_id["card_space"]["level"] == "unknown" and "does not measure it" in by_id["card_space"]["text"]
    assert by_id["detector"]["level"] == "ok" and by_id["detector"]["since"] is not None
    assert by_id["blink_signin"]["level"] == "unknown" and by_id["push"]["level"] == "unknown"
    assert body["checked_at"] is not None


async def test_a_display_that_goes_quiet_is_bad_after_ten_minutes_then_recovers(running):
    hub = running.hub
    hub.detector = hub.detection.detector = FakeDetector()
    now = time.time()
    hub.db.execute("UPDATE devices SET last_seen_at=?, online=0 WHERE id=?", (now - 300, DEVICE_ID))
    hub.health.evaluate(now)
    assert hub.db.scalar("SELECT level FROM health_state WHERE check_id='display_offline'") == "ok"
    hub.db.execute("UPDATE devices SET last_seen_at=? WHERE id=?", (now - 700, DEVICE_ID))
    assert ("display_offline", "bad", "ok") in hub.health.evaluate(now)
    hub.devices.touch(DEVICE_ID)
    assert ("display_offline", "ok", "bad") in hub.health.evaluate()
    texts = [r["message"] for r in hub.db.all("SELECT message FROM events WHERE code='health_display_offline' ORDER BY created_at")]
    assert texts[0].startswith(f"Health: Display offline: Display {DEVICE_ID} has not been in touch for 11 min")
    assert texts[1].startswith("Health: Display offline: Recovered:")


async def test_card_space_and_wifi_from_the_displays_heartbeats(running):
    hub = running.hub
    now = time.time()
    hub.devices.heartbeat(DEVICE_ID, {"t": "status", "sd": {"ok": True, "free_mb": 1200}, "wifi": {"rssi": -60, "drops": 8}})
    for i, drops in enumerate((3, 9, 2, 8)):  # a reboot in between: 6 + 2 + 6 = 14 drops
        hub.db.execute("INSERT INTO device_metrics (device_id, ts, drops) VALUES (?, ?, ?)", (DEVICE_ID, now - 3000 + i * 600, drops))
    out = run_checks(hub.health.snapshot(now), hub.config.doc.system.health)
    assert out["card_space"].level == "warn" and "1.2 GB free" in out["card_space"].text
    assert out["wifi"].level == "warn" and "14 times" in out["wifi"].text


async def test_no_clips_compares_movement_pushes_with_clips_filed(running):
    hub = running.hub
    now = time.time()
    hub.push.enabled = lambda: True  # type: ignore[method-assign]
    for i in range(5):
        health.record_push_mark(hub.db, "doorbell", now - 3600 + i * 60, "motion")
    health.record_push_mark(hub.db, "doorbell", now - 60, "motion")  # too fresh to expect its clip yet
    out = run_checks(hub.health.snapshot(now), hub.config.doc.system.health)
    assert out["no_clips"].level == "warn" and "movement 5 times" in out["no_clips"].text
    hub.db.execute(
        "INSERT INTO clips (volume, src_path, size, state, part_name, camera_id, start_utc, created_at, completed_at) "
        "VALUES ('v', 'p', 1, 'complete', 'x', 'doorbell', ?, ?, ?)", (now - 1800, now, now),
    )
    assert run_checks(hub.health.snapshot(now), hub.config.doc.system.health)["no_clips"].level == "ok"
    # marks older than 14 days go
    health.record_push_mark(hub.db, "doorbell", now - 15 * 86400, "motion")
    hub.health._pruned_at = 0
    hub.health._prune(now)
    assert hub.db.scalar("SELECT COUNT(*) FROM push_marks WHERE ts < ?", (now - 14 * 86400,)) == 0
    assert hub.db.scalar("SELECT COUNT(*) FROM push_marks") == 6


async def test_the_drive_state_follows_blinks_pushes(make_push_hub):  # noqa: F811
    removed = {**PRESS, "id": "u1", "category": "local_storage", "event_type": "local_storage_usb_removed", "kind": None, "camera": {}}
    inserted = {**removed, "id": "u2", "event_type": "local_storage_usb_inserted", "sent_ago": 0.5}
    running = await make_push_hub([*UP, {"sleep": 1.0}, removed, {"sleep": 1.0}, inserted])
    hub = running.hub
    hub.health.first_run_s = 0.0
    await until(lambda: hub.health.drive().get("state") == "removed")
    # the push wakes the watch at once: no waiting for the next minute
    await until(lambda: hub.db.scalar("SELECT alerted FROM health_state WHERE check_id='drive_removed'") == "bad", timeout=10)
    await until(lambda: hub.health.drive().get("state") == "inserted")
    await until(lambda: hub.db.scalar("SELECT alerted FROM health_state WHERE check_id='drive_removed'") == "ok", timeout=10)
    assert dict(hub.push.other) == {"local_storage/local_storage_usb_removed": 1, "local_storage/local_storage_usb_inserted": 1}
    assert [r["outcome"] for r in hub.push.recent][:2] == ["drive inserted", "drive removed"]
    texts = [r["message"] for r in hub.db.all("SELECT message FROM events WHERE code='health_drive_removed' ORDER BY created_at")]
    assert "removed" in texts[0] and texts[1].startswith("Health: Drive removed: Recovered: The Sync Module has its drive (Blink reported it inserted)")


async def test_a_display_seeing_the_sync_module_write_clears_a_removal(running):
    hub = running.hub
    hub.health.drive_changed("removed", time.time() - 5)
    assert run_checks(hub.health.snapshot(), hub.config.doc.system.health)["drive_removed"].level == "bad"
    hub.devices.heartbeat(DEVICE_ID, {"t": "status", "usb": {"state": "host_idle"}})
    assert run_checks(hub.health.snapshot(), hub.config.doc.system.health)["drive_removed"].level == "bad"  # idle proves nothing
    hub.devices.heartbeat(DEVICE_ID, {"t": "status", "usb": {"state": "host_writing"}})
    out = run_checks(hub.health.snapshot(), hub.config.doc.system.health)["drive_removed"]
    assert out.level == "ok" and "a display saw the Sync Module write" in out.text
    # an older report never overrides a newer one
    hub.health.drive_changed("removed", time.time() - 3600)
    assert hub.health.drive()["state"] == "inserted"


async def test_motion_pushes_are_kept_as_marks(make_push_hub):  # noqa: F811
    running = await make_push_hub([*UP, {"sleep": 1.0}, MOTION, PRESS])
    hub = running.hub
    await until(lambda: hub.db.scalar("SELECT COUNT(*) FROM push_marks") == 2)
    kinds = sorted(r["type"] for r in hub.db.all("SELECT type FROM push_marks"))
    assert kinds == ["motion", "press"]
