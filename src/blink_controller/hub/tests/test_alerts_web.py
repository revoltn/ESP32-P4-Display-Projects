"""The alert routes on the web listener, unread per user, label filters, and what deletion removes (N1 design 1.1, 1.5)."""

from __future__ import annotations

import time

from blink_hub.db import Database

from conftest import Running
from fake_detector import FakeDetector

ALL_PEOPLE = {"id": "people", "labels": ["person"], "cooldown_s": {"per_camera": 0}}


async def filled(make_running, card, *, rules=(ALL_PEOPLE,), max_age=10_000_000, detector=None) -> Running:
    running = await make_running(detector=detector or FakeDetector())
    running.hub.config.patch({"system": {"alerts": {"max_age_s": max_age}, "alert_rules": list(rules)}}, if_match=None, actor="test")
    summary = await running.sim(card)
    assert summary.filed == len(card.uploads)
    running.trust_proxy()
    return running


def event_ids(running: Running) -> list[str]:
    return [r["id"] for r in running.hub.db.all("SELECT id FROM events WHERE kind='motion' ORDER BY ts DESC, id DESC")]


# ---- unread per user -------------------------------------------------------------------------------------


async def test_unread_is_kept_per_user_and_mark_all_reviewed_moves_only_the_callers_mark(make_running, card):
    running = await filled(make_running, card)
    total = len(event_ids(running))
    assert total == len(card.uploads) and running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE severity='alert'") == total
    first = event_ids(running)[0]

    async with running.web_client(role="viewer", user="kim") as kim, running.web_client(role="viewer", user="alex") as alex:
        assert (await kim.get("/api/v1/alerts/state")).json()["unread"] == total
        await kim.patch(f"/api/v1/events/{first}", json={"reviewed": True})
        assert (await kim.get("/api/v1/alerts/state")).json()["unread"] == total - 1
        assert (await alex.get("/api/v1/alerts/state")).json()["unread"] == total  # alex has read nothing
        assert (await kim.get(f"/api/v1/events/{first}")).json()["unread"] is False
        assert (await alex.get(f"/api/v1/events/{first}")).json()["unread"] is True

        unread = (await alex.get("/api/v1/events", params={"unread": "true", "limit": 200})).json()["events"]
        assert len(unread) == total and all(e["unread"] for e in unread)
        read = (await kim.get("/api/v1/events", params={"unread": "false", "limit": 200})).json()["events"]
        assert [e["id"] for e in read] == [first]

        per_camera = {c["id"]: c["unreviewed"] for c in (await kim.get("/api/v1/cameras")).json()["cameras"]}
        alex_cameras = {c["id"]: c["unreviewed"] for c in (await alex.get("/api/v1/cameras")).json()["cameras"]}
        assert sum(alex_cameras.values()) == total and sum(per_camera.values()) == total - 1

        marked = (await kim.post("/api/v1/events/mark-all-reviewed")).json()
        assert marked["unread"] == 0 and marked["unread_alerts"] == 0 and marked["read_before"] <= time.time() + 1
        assert (await kim.get("/api/v1/events", params={"unread": "true"})).json()["events"] == []
        assert (await alex.get("/api/v1/alerts/state")).json()["unread"] == total
        assert sum(c["unreviewed"] for c in (await kim.get("/api/v1/cameras")).json()["cameras"]) == 0


async def test_the_mark_can_be_given_and_never_moves_backwards(make_running, card):
    running = await filled(make_running, card)
    stamps = sorted(running.hub.db.all("SELECT ts FROM events WHERE kind='motion'"), key=lambda r: r["ts"])
    middle = stamps[len(stamps) // 2]["ts"]
    older = [r for r in stamps if r["ts"] > middle]
    async with running.web_client(role="viewer", user="kim") as kim:
        body = (await kim.post("/api/v1/events/mark-all-reviewed", json={"before": middle})).json()
        assert body["read_before"] == middle and body["unread"] == len(older)
        again = (await kim.post("/api/v1/events/mark-all-reviewed", json={"before": stamps[0]["ts"]})).json()
        assert again["read_before"] == middle  # an earlier mark does not undo a later one
        assert (await kim.post("/api/v1/events/mark-all-reviewed", json={"surprise": 1})).status_code == 422


# ---- label filters ----------------------------------------------------------------------------------------


async def test_events_can_be_filtered_by_label(make_running, card):
    running = await filled(make_running, card, rules=(), detector=FakeDetector(lambda i: []))
    first, second, third, *_ = event_ids(running)
    running.hub.events.set_analysis(first, {"state": "done"}, {"person": {"score": 0.9, "frames": 3}})
    running.hub.events.set_analysis(second, {"state": "done"}, {"vehicle": {"score": 0.8, "frames": 2}})
    running.hub.events.set_analysis(third, {"state": "done"}, {"person": {"score": 0.7, "frames": 2}, "animal": {"score": 0.6, "frames": 2}})
    async with running.web_client(role="viewer") as web:
        async def ids(**params):
            return {e["id"] for e in (await web.get("/api/v1/events", params={"limit": 200, **params})).json()["events"]}

        assert await ids(label="person") == {first, third}
        assert await ids(label="vehicle") == {second}
        assert await ids(label="vehicle,animal") == {second, third}
        assert await ids(label=["person", "vehicle"]) == {first, second, third}
        assert await ids(label="person", severity="alert") == set()  # no rule: nothing is an alert
        assert (await web.get("/api/v1/events", params={"label": "ghost"})).status_code == 400
        shown = (await web.get(f"/api/v1/events/{third}")).json()
        assert {(x["label"], x["frames"]) for x in shown["labels"]} == {("person", 2), ("animal", 2)}


# ---- the alert list and why something was held back --------------------------------------------------------


async def test_alerts_list_filters_and_pages_and_event_shows_why_it_was_held(make_running, card):
    running = await filled(make_running, card, max_age=600)  # the card's clips are hours or days old: every match is a backlog
    held = running.hub.db.all("SELECT * FROM alerts")
    assert held and all(r["fired"] == 0 and r["reason"] == "backlog" for r in held)
    async with running.web_client(role="viewer") as web:
        page = (await web.get("/api/v1/alerts", params={"limit": 3})).json()
        assert len(page["alerts"]) == 3 and page["next"] == page["alerts"][-1]["id"]
        rest = (await web.get("/api/v1/alerts", params={"limit": 200, "before": page["next"]})).json()
        assert len(page["alerts"]) + len(rest["alerts"]) == len(held) and rest["next"] is None
        assert (await web.get("/api/v1/alerts", params={"fired": "true"})).json()["alerts"] == []
        sample = page["alerts"][0]
        assert (sample["fired"], sample["reason"], sample["rule"], sample["label"], sample["title"]) == (False, "backlog", "people", "person", sample["title"])
        assert (await web.get("/api/v1/alerts", params={"event": sample["event"]})).json()["alerts"] == [sample]
        why = (await web.get(f"/api/v1/events/{sample['event']}")).json()
        assert why["severity"] == "alert" and why["notifications"][0]["fired"] is False and why["notifications"][0]["reason"] == "backlog"
        # The alert badge counts alert events even though nothing was sent.
        assert (await web.get("/api/v1/alerts/state")).json()["unread"] == len(held)


async def test_alert_state_shows_targets_snoozes_detector_and_the_cap(make_running):
    running = await make_running(detector=FakeDetector())
    running.hub.config.patch({"system": {"alert_targets": [{"name": "slack", "secret": "alert_slack"}, {"name": "ntfy", "secret": "alert_ntfy", "enabled": False}],
                                         "alerts": {"max_per_hour": 7}}}, if_match=None, actor="test")
    running.hub.secrets.set("alert_slack", "json://127.0.0.1:9/x")
    running.trust_proxy()
    async with running.web_client(role="viewer") as web:
        state = (await web.get("/api/v1/alerts/state")).json()
    assert state["targets"] == [{"name": "slack", "enabled": True, "secret_set": True}, {"name": "ntfy", "enabled": False, "secret_set": False}]
    assert state["rate"] == {"max_per_hour": 7, "sent_last_hour": 0, "limited": False}
    assert state["detector"]["state"] == "ready" and state["snoozes"] == [] and state["unread"] == 0


# ---- snooze ---------------------------------------------------------------------------------------------------


async def test_snooze_routes_validate_scope_and_time_and_family_or_admin_may_use_them(make_running, card):
    running = await filled(make_running, card, rules=(ALL_PEOPLE,))
    async with running.web_client(role="viewer", user="vic") as viewer:  # kents_plan_v02 2.2: snooze is family and admin
        got = await viewer.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 30})
        assert (got.status_code, got.json()["error"]) == (403, "family_required")
        assert (await viewer.delete("/api/v1/alerts/snooze/all")).status_code == 403
    async with running.web_client(role="family", user="kim") as web:
        made = await web.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 30})
        assert made.status_code == 200
        (snooze,) = made.json()["snoozes"]
        assert snooze["scope"] == "all" and snooze["by"] == "kim" and 1790 < snooze["until"] - time.time() <= 1801
        await web.post("/api/v1/alerts/snooze", json={"scope": "camera:front", "until": time.time() + 3600})
        await web.post("/api/v1/alerts/snooze", json={"scope": "rule:people", "minutes": 5})
        scopes = [s["scope"] for s in (await web.get("/api/v1/alerts/state")).json()["snoozes"]]
        assert scopes == ["all", "camera:front", "rule:people"]

        for bad in ({"scope": "camera:ghost", "minutes": 5}, {"scope": "rule:ghost", "minutes": 5}, {"scope": "everything", "minutes": 5},
                    {"scope": "all"}, {"scope": "all", "minutes": 5, "until": time.time() + 99}, {"scope": "all", "until": time.time() - 5}):
            got = await web.post("/api/v1/alerts/snooze", json=bad)
            assert got.status_code == 422, bad
        assert (await web.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 0})).status_code == 422

        assert (await web.delete("/api/v1/alerts/snooze/camera:front")).status_code == 204
        assert (await web.delete("/api/v1/alerts/snooze/camera:front")).status_code == 404
        assert [s["scope"] for s in (await web.get("/api/v1/alerts/state")).json()["snoozes"]] == ["all", "rule:people"]


async def test_a_snooze_set_on_the_web_holds_back_the_next_alert(make_running, card):
    running = await make_running(detector=FakeDetector())
    running.hub.config.patch({"system": {"cameras": [{"id": "doorbell", "name": "Doorbell"}], "alerts": {"max_age_s": 10_000_000},
                                         "alert_rules": [ALL_PEOPLE]}}, if_match=None, actor="test")
    running.trust_proxy()
    async with running.web_client(role="family") as web:
        assert (await web.post("/api/v1/alerts/snooze", json={"scope": "camera:doorbell", "minutes": 10})).status_code == 200
    await running.upload(card, "08-00-00_Doorbell_001")
    await running.hub.pipeline.drain(60)
    (row,) = running.hub.db.all("SELECT fired, reason FROM alerts")
    assert (row["fired"], row["reason"]) == (0, "snoozed")


# ---- configuration through the web ------------------------------------------------------------------------------


async def test_a_bad_rule_is_refused_with_the_reason(make_running):
    running = await make_running()
    running.trust_proxy()
    async with running.web_client(role="admin") as admin:
        etag = (await admin.get("/api/v1/config")).headers["etag"]
        bad = await admin.patch("/api/v1/config", headers={"If-Match": etag}, json={"system": {"alert_rules": [{"id": "r", "title": "{evil}"}]}})
        assert bad.status_code == 422 and "unknown name {evil}" in bad.json()["detail"]
        ghost = await admin.patch("/api/v1/config", headers={"If-Match": etag}, json={"system": {"alert_rules": [{"id": "r", "targets": ["ghost"]}]}})
        assert ghost.status_code == 422 and "unknown target" in ghost.json()["detail"]
        ok = await admin.patch("/api/v1/config", headers={"If-Match": etag}, json={"system": {"alert_rules": [{"id": "r", "name": "Anyone at the door"}]}})
        assert ok.status_code == 200


# ---- cameras ----------------------------------------------------------------------------------------------------


async def test_cameras_carry_the_armed_state_on_both_listeners(make_running, card):
    running = await filled(make_running, card)
    running.hub.camera_status["doorbell"] = {"online": True, "battery": "ok", "armed": True}
    running.hub.camera_status["front"] = {"online": True, "battery": "ok", "armed": False}
    async with running.web_client(role="viewer") as web, running.device_client() as dev:
        for client in (web, dev):
            cams = {c["id"]: c for c in (await client.get("/api/v1/cameras")).json()["cameras"]}
            assert (cams["doorbell"]["armed"], cams["front"]["armed"], cams["side"]["armed"]) == (True, False, None)
            assert set(cams["doorbell"]["last_alert"]) == {"event", "ts", "label", "title"}


# ---- deleting and the database -----------------------------------------------------------------------------------


async def test_deleting_an_event_removes_its_labels_and_alert_records(make_running, card):
    running = await filled(make_running, card)
    victim, keeper = event_ids(running)[:2]
    for table in ("event_labels", "alerts"):
        assert running.hub.db.scalar(f"SELECT COUNT(*) FROM {table} WHERE event_id=?", (victim,)) >= 1
    running.hub.retention.delete_event(victim)
    for table in ("event_labels", "alerts"):
        assert running.hub.db.scalar(f"SELECT COUNT(*) FROM {table} WHERE event_id=?", (victim,)) == 0
        assert running.hub.db.scalar(f"SELECT COUNT(*) FROM {table} WHERE event_id=?", (keeper,)) >= 1


def test_the_new_tables_are_additive_and_the_schema_number_is_unchanged(tmp_path):
    from blink_hub import db as dbmod

    path = tmp_path / "hub.sqlite"
    first = Database(path)
    first.open()
    assert dbmod.SCHEMA_VERSION == 1 and first.get_meta("schema_version") == "1"
    tables = {r["name"] for r in first.all("SELECT name FROM sqlite_master WHERE type='table'")}
    assert {"event_labels", "alerts", "user_state", "snoozes"} <= tables
    first.execute("INSERT INTO snoozes (scope, until, by, at) VALUES ('all', 1, 'kim', 1)")
    first.close()
    second = Database(path)  # opening again (a restart, or the previous image) neither fails nor loses anything
    second.open()
    assert second.scalar("SELECT COUNT(*) FROM snoozes") == 1
    second.close()


async def test_a_display_gets_its_alert_settings_with_its_configuration(make_running):
    running = await make_running()
    async with running.device_client() as dev:
        alerts = (await dev.get("/api/v1/device/config")).json()["device"]["alerts"]
        assert alerts == {"banner": True, "banner_s": 20, "chime": True, "chime_volume": 45, "quiet": "22:00-07:00",
                          "cameras": [], "ring_s": 30, "hl_s": 30}
        etag = (await dev.get("/api/v1/device/config")).headers["etag"]
        changed = await dev.patch("/api/v1/device/config", headers={"If-Match": etag}, json={"device": {"alerts": {"hl_s": 90, "cameras": ["front"]}}})
        assert changed.status_code == 200 and changed.json()["device"]["alerts"]["hl_s"] == 90
        refused = await dev.patch("/api/v1/device/config", headers={"If-Match": changed.headers["etag"]}, json={"device": {"alerts": {"quiet": "late"}}})
        assert refused.status_code == 422
