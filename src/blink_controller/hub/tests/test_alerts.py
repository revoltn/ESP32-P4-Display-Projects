"""Alert rules (N1 design 1.3): the pure matching and holding rules, then the service writing alert rows."""

from __future__ import annotations

import asyncio
import json
from datetime import datetime, timedelta
from zoneinfo import ZoneInfo

import pytest
from pydantic import ValidationError

from blink_hub import alerts
from blink_hub.alerts import DAYS, Facts, evaluate, hold_reason, in_schedule, render
from blink_hub.config_models import AlertRuleCfg, ConfigDoc, ScheduleCfg, ZoneCfg

BRISBANE = ZoneInfo("Australia/Brisbane")  # no daylight saving: fixed UTC+10
LOWER_HALF = [[0, 0.5], [1, 0.5], [1, 1], [0, 1]]
UPPER_HALF = [[0, 0], [1, 0], [1, 0.5], [0, 0.5]]


def local(day_offset_from_friday: int, hh: int, mm: int = 0) -> datetime:
    friday = datetime(2026, 11, 27, tzinfo=BRISBANE)
    assert DAYS[friday.weekday()] == "fri"
    return (friday + timedelta(days=day_offset_from_friday)).replace(hour=hh, minute=mm)


def rule(**kw) -> AlertRuleCfg:
    return AlertRuleCfg(id=kw.pop("id", "r1"), **kw)


def facts(ts: float = 1_800_000_000.0, labels=("person",), camera="front", kind="motion", zones=(), armed=None, analysis="auto", box=(0.4, 0.2, 0.2, 0.6)) -> Facts:
    if analysis == "auto":
        analysis = {
            "state": "done", "labels": {k: {"score": 0.9, "frames": 3} for k in labels},
            "hits": [{"f": 0, "k": k, "l": k, "s": 0.9, "b": list(box)} for k in labels],
        }
    return Facts(event_id="ev_1", camera_id=camera, camera_name="Front door", kind=kind, ts=ts, analysis=analysis,
                 zones=[ZoneCfg(**z) if isinstance(z, dict) else z for z in zones], tz=BRISBANE, armed=armed)


# ---- configuration --------------------------------------------------------------------------------


def system(**kw):
    return ConfigDoc.model_validate({"system": kw})


def test_template_names_are_a_whitelist_and_nothing_can_reach_into_objects():
    system(alert_rules=[{"id": "r", "title": "{what} at {camera} ({zones}) {time} {date} {rule} {label} {camera_id} {event_id} {base_url}"}])
    for bad in ("{nope}", "{camera.__class__}", "{0}", "{}", "{camera!r}"):
        with pytest.raises(ValidationError, match="unknown name"):
            system(alert_rules=[{"id": "r", "title": bad}])
    with pytest.raises(ValidationError):
        system(alert_rules=[{"id": "r", "body": "{secret}"}])
    with pytest.raises(ValidationError):
        system(alert_rules=[{"id": "r", "link": "{base_url}/x/{evil}"}])


def test_rule_targets_and_required_zones_must_exist():
    target = {"name": "slack", "secret": "alert_slack"}
    zone = {"id": "drive", "camera_id": "front", "name": "Drive", "polygon": LOWER_HALF}
    system(alert_targets=[target], zones=[zone], alert_rules=[{"id": "r", "targets": ["slack"], "required_zones": ["drive"]}])
    with pytest.raises(ValidationError, match="unknown target 'nope'"):
        system(alert_targets=[target], alert_rules=[{"id": "r", "targets": ["nope"]}])
    with pytest.raises(ValidationError, match="unknown zone 'drive'"):
        system(alert_rules=[{"id": "r", "required_zones": ["drive"]}])


def test_new_settings_have_the_designed_defaults():
    doc = ConfigDoc()
    assert doc.system.alerts.model_dump() == {"max_age_s": 600, "max_per_hour": 20}
    assert doc.system.detection.objects.model_dump() == {
        "enabled": True, "min_score": 0.5, "strong_score": 0.8, "min_frames": 2, "max_frames": 24, "budget_s": 20, "ignore_static": True,
    }
    r = AlertRuleCfg(id="x")
    assert (r.title, r.labels, r.in_app, r.external, r.name) == ("{what} at {camera}", [], True, True, "")
    device = ConfigDoc.model_validate({"esp_devices": {"display-1": {}}}).esp_devices["display-1"]
    assert device.alerts.model_dump() == {
        "banner": True, "banner_s": 20, "chime": True, "chime_volume": 45, "quiet": "22:00-07:00", "cameras": [], "ring_s": 30, "hl_s": 30,
    }
    assert all(len(key) < 24 for key in device.alerts.model_dump())


def test_old_rule_documents_still_load():
    doc = system(alert_rules=[{"id": "old", "cameras": ["front"], "title": "{camera}: motion in {zones}"}])
    assert doc.system.alert_rules[0].cameras == ["front"]


# ---- schedule ---------------------------------------------------------------------------------------


@pytest.mark.parametrize(
    "when, expected",
    [
        (local(0, 23, 30), True),   # Friday evening, inside
        (local(1, 2, 0), True),     # Saturday 02:00: the same window, past midnight
        (local(1, 5, 59), True),
        (local(1, 6, 0), False),    # the end is exclusive
        (local(1, 23, 30), False),  # Saturday evening: the window is Friday's
        (local(0, 5, 0), False),    # Friday 05:00 is Thursday's window, and Thursday is not listed
        (local(0, 12, 0), False),
        (local(0, 22, 0), True),    # the start is inclusive
    ],
)
def test_a_window_past_midnight_belongs_to_the_day_it_starts(when, expected):
    schedule = ScheduleCfg.model_validate({"windows": [{"days": ["fri"], "start": "22:00", "end": "06:00"}]})
    assert in_schedule(schedule, when) is expected


def test_schedule_windows_same_day_all_day_empty_and_several():
    assert in_schedule(ScheduleCfg(), local(0, 3))  # no windows = always
    office = ScheduleCfg.model_validate({"windows": [{"days": ["mon", "tue", "wed", "thu", "fri"], "start": "09:00", "end": "17:00"}]})
    assert in_schedule(office, local(0, 9, 0)) and not in_schedule(office, local(0, 17, 0)) and not in_schedule(office, local(1, 10))
    whole_day = ScheduleCfg.model_validate({"windows": [{"days": ["sat"], "start": "00:00", "end": "00:00"}]})
    assert in_schedule(whole_day, local(1, 15)) and not in_schedule(whole_day, local(0, 15))
    two = ScheduleCfg.model_validate({"windows": [{"days": ["fri"], "start": "08:00", "end": "09:00"}, {"days": ["fri"], "start": "20:00", "end": "21:00"}]})
    assert in_schedule(two, local(0, 8, 30)) and in_schedule(two, local(0, 20, 30)) and not in_schedule(two, local(0, 12))


# ---- matching ---------------------------------------------------------------------------------------


def test_matching_by_camera_kind_and_labels_and_no_analysis_never_matches_a_label_rule():
    assert evaluate(rule(), facts()).ok
    assert not evaluate(rule(cameras=["back"]), facts()).ok
    assert evaluate(rule(cameras=["front"], labels=["person"]), facts()).labels == ["person"]
    assert not evaluate(rule(labels=["vehicle"]), facts(labels=("person",))).ok
    assert evaluate(rule(labels=["person", "vehicle"]), facts(labels=("vehicle", "person"))).labels == ["person", "vehicle"]
    assert not evaluate(rule(kinds=["doorbell"]), facts()).ok and evaluate(rule(kinds=["doorbell"]), facts(kind="doorbell")).ok
    assert not evaluate(rule(enabled=False), facts()).ok and not evaluate(rule(severity="detection"), facts()).ok
    skipped = {"skipped": "no_model"}
    assert not evaluate(rule(labels=["person"]), facts(analysis=skipped)).ok  # fail closed
    assert not evaluate(rule(labels=["person"]), facts(analysis=None)).ok
    assert evaluate(rule(), facts(analysis=skipped)).ok  # "any movement" needs no detector


def test_required_zones_use_the_feet_of_a_counted_detection():
    drive = {"id": "drive", "camera_id": "front", "name": "Drive", "polygon": LOWER_HALF}
    sky = {"id": "sky", "camera_id": "front", "name": "Sky", "polygon": UPPER_HALF}
    street = {"id": "street", "camera_id": "front", "name": "Street", "kind": "ignore", "polygon": LOWER_HALF}
    need = rule(required_zones=["drive"], labels=["person"])
    hit = evaluate(need, facts(zones=[drive, sky, street]))  # feet at (0.5, 0.8): in the drive
    assert hit.ok and hit.zones == ["Drive"]
    assert not evaluate(rule(required_zones=["sky"]), facts(zones=[drive, sky])).ok
    assert not evaluate(rule(required_zones=["street"]), facts(zones=[street])).ok  # ignore zones are never required
    assert not evaluate(rule(required_zones=["drive"]), facts(zones=[drive], analysis={"skipped": "no_model"})).ok
    assert not evaluate(rule(required_zones=["drive"], labels=["vehicle"]), facts(zones=[drive], labels=("person",))).ok


def test_armed_state_unknown_passes():
    armed_only, disarmed_only = rule(armed="armed"), rule(armed="disarmed")
    assert evaluate(armed_only, facts(armed=True)).ok and not evaluate(armed_only, facts(armed=False)).ok
    assert evaluate(disarmed_only, facts(armed=False)).ok and not evaluate(disarmed_only, facts(armed=True)).ok
    assert evaluate(armed_only, facts(armed=None)).ok and evaluate(disarmed_only, facts(armed=None)).ok


def test_schedule_is_read_in_the_events_local_time():
    night = rule(schedule={"windows": [{"days": list(DAYS), "start": "22:00", "end": "06:00"}]})
    assert evaluate(night, facts(ts=local(0, 23).timestamp())).ok
    assert not evaluate(night, facts(ts=local(0, 12).timestamp())).ok


def test_templates_are_substituted_by_name_and_titles_are_cut():
    values = {"what": "Person", "camera": "Front door"}
    assert render("{what} at {camera} {unknown} {}", values) == "Person at Front door {unknown} {}"
    assert len(alerts.clip_title("x" * 300)) == alerts.TITLE_MAX
    assert alerts.what_text(["person", "vehicle"], "motion") == "Person and vehicle"
    assert alerts.what_text([], "motion") == "Movement" and alerts.what_text([], "doorbell") == "Doorbell"


# ---- holding back -----------------------------------------------------------------------------------

NOW = 1_800_000_000.0


def held(r: AlertRuleCfg | None = None, **kw):
    args = dict(ts=NOW - 5, now=NOW, max_age_s=600, snoozed=False, fired_camera=[], fired_global=[], external=False, rate_limited=False)
    args.update(kw)
    return hold_reason(r or rule(), **args)


def test_reasons_come_in_order_and_none_means_fire():
    both = rule(cooldown_s={"per_camera": 120, "global": 45})
    assert held(both) is None
    assert held(both, ts=NOW - 601) == "backlog"
    assert held(both, ts=NOW - 601, snoozed=True, fired_camera=[NOW - 600]) == "backlog"  # first hit wins
    assert held(both, snoozed=True, fired_camera=[NOW - 10]) == "snoozed"
    assert held(both, fired_camera=[NOW - 100], fired_global=[NOW - 20]) == "cooldown"
    assert held(both, fired_global=[NOW - 20]) == "cooldown_global"
    assert held(both, fired_camera=[NOW - 130], fired_global=[NOW - 50]) is None  # both windows have passed


def test_cooldown_is_by_event_time_in_either_direction():
    r = rule(cooldown_s={"per_camera": 120})
    # A newer clip fired first and an older one arrives afterwards: it is inside the window too.
    assert held(r, ts=NOW - 60, fired_camera=[NOW]) == "cooldown"
    assert held(r, ts=NOW - 130, fired_camera=[NOW]) is None
    assert held(rule(cooldown_s={"per_camera": 0}), fired_camera=[NOW - 1]) is None  # 0 = off


def test_the_hourly_cap_holds_a_rule_that_has_no_in_app_part():
    assert held(rule(in_app=False), external=True, rate_limited=True) == "rate_limit"
    assert held(rule(in_app=True), external=True, rate_limited=True) is None  # the displays still hear it
    assert held(rule(in_app=False), external=False, rate_limited=True) is None


# ---- the service, with a real database -----------------------------------------------------------------


class Sender:
    """Stands in for Apprise: records every call and answers as told."""

    def __init__(self) -> None:
        self.calls: list[tuple] = []
        self.answer: tuple[bool, str] = (True, "")

    def __call__(self, url, title, body, attach, storage):
        self.calls.append((url, title, body, attach))
        return self.answer


async def hub_for(make_running, **kw):
    sender = Sender()
    running = await make_running(notify_options={"send": sender})
    return running.hub, sender


def configure(hub, rules, *, targets=(), zones=(), **system) -> None:
    hub.config.patch(
        {"system": {"alert_rules": rules, "alert_targets": list(targets), "zones": list(zones), **system}}, if_match=None, actor="test"
    )
    for t in targets:
        hub.secrets.set(t["secret"], f"json://127.0.0.1:9/{t['name']}")


def add_event(hub, event_id: str, ts: float, *, camera="front", labels=("person",), analysis="auto", kind="motion") -> Facts:
    hub.db.execute(
        "INSERT INTO events (id, ts, created_at, kind, source, camera_id, severity) VALUES (?, ?, ?, ?, 'clip', ?, 'detection')",
        (event_id, ts, ts, kind, camera),
    )
    if analysis == "auto":
        analysis = {
            "state": "done", "labels": {k: {"score": 0.9, "frames": 3} for k in labels},
            "hits": [{"f": 0, "k": k, "l": k, "s": 0.9, "b": [0.4, 0.2, 0.2, 0.6]} for k in labels],
            "best": {"f": 0, "t": 0.0, "k": "person", "s": 0.9, "b": [0.4, 0.2, 0.2, 0.6]},
        }
    hub.events.set_analysis(event_id, analysis, analysis.get("labels", {}) if isinstance(analysis, dict) else {})
    found = hub.alerts.facts_for(event_id)
    assert found is not None
    return found


def run(hub, facts_: Facts, now: float):
    return hub.alerts.apply(facts_, hub.config.doc.system.alert_rules, hub.config.doc, now)


def rows(hub, event_id: str | None = None):
    sql = "SELECT * FROM alerts" + (" WHERE event_id=?" if event_id else "") + " ORDER BY id"
    return hub.db.all(sql, (event_id,) if event_id else ())


def severity(hub, event_id: str) -> str:
    return hub.db.scalar("SELECT severity FROM events WHERE id=?", (event_id,))


async def test_a_match_writes_one_row_one_message_and_raises_the_severity(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "people", "labels": ["person"], "title": "{what} at {camera}"}])
    now = NOW
    outcome = run(hub, add_event(hub, "ev_a", now - 20), now)
    assert outcome is not None
    message, to_send, changed = outcome
    assert changed and to_send == [] and severity(hub, "ev_a") == "alert"
    (row,) = rows(hub, "ev_a")
    assert (row["fired"], row["reason"], row["rule_id"], row["label"]) == (1, None, "people", "person")
    assert message.model_dump(exclude_none=True) == {
        "t": "alert", "camera": "front", "kind": "motion", "ts": int(now - 20), "event": "ev_a", "label": "person",
        "title": "Person at front", "rule": "people",
    }
    assert len(message.model_dump_json(exclude_none=True)) < 600


async def test_running_the_same_event_again_changes_nothing(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "people", "labels": ["person"]}])
    event = add_event(hub, "ev_a", NOW - 20)
    first = run(hub, event, NOW)
    again = run(hub, event, NOW + 5)
    assert first[0] is not None and again[0] is None and again[1] == [] and again[2] is False
    assert len(rows(hub)) == 1


async def test_a_held_back_match_still_makes_the_event_an_alert(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "people", "labels": ["person"]}])
    message, to_send, _ = run(hub, add_event(hub, "ev_old", NOW - 3600), NOW)
    assert message is None and to_send == []
    (row,) = rows(hub)
    assert (row["fired"], row["reason"]) == (0, "backlog") and severity(hub, "ev_old") == "alert"


async def test_a_detector_that_was_skipped_fails_closed(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "people", "labels": ["person"]}, {"id": "any"}])
    outcome = run(hub, add_event(hub, "ev_s", NOW - 5, analysis={"skipped": "no_model"}), NOW)
    assert [r["rule_id"] for r in rows(hub)] == ["any"]  # only the rule that needs no label
    assert outcome[0].rule == "any" and outcome[0].label is None


async def test_cooldown_works_by_event_time_when_clips_arrive_out_of_order(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "people", "labels": ["person"], "cooldown_s": {"per_camera": 120}}], alerts={"max_age_s": 100000})
    newest = run(hub, add_event(hub, "ev_new", NOW - 10), NOW)
    older_inside = run(hub, add_event(hub, "ev_mid", NOW - 70), NOW)       # arrives later, 60 s before the fired one
    older_outside = run(hub, add_event(hub, "ev_far", NOW - 200), NOW)     # 190 s before it
    other_camera = run(hub, add_event(hub, "ev_side", NOW - 10, camera="side"), NOW)
    assert newest[0] is not None and older_inside[0] is None and older_outside[0] is not None and other_camera[0] is not None
    reasons = {r["event_id"]: r["reason"] for r in rows(hub)}
    assert reasons == {"ev_new": None, "ev_mid": "cooldown", "ev_far": None, "ev_side": None}


async def test_global_cooldown_spans_cameras(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "people", "cooldown_s": {"per_camera": 0, "global": 45}}])
    run(hub, add_event(hub, "ev_1", NOW - 30, camera="front"), NOW)
    run(hub, add_event(hub, "ev_2", NOW - 10, camera="side"), NOW)
    run(hub, add_event(hub, "ev_3", NOW - 100, camera="back"), NOW)
    assert {r["event_id"]: r["reason"] for r in rows(hub)} == {"ev_1": None, "ev_2": "cooldown_global", "ev_3": None}


async def test_snoozes_hold_back_by_rule_text_all_camera_and_rule_scope(make_running):
    hub, _ = await hub_for(make_running)
    until_text = datetime.fromtimestamp(NOW + 3600, tz=BRISBANE).isoformat()
    configure(hub, [
        {"id": "texted", "cameras": ["front"], "snooze_until": until_text, "cooldown_s": {"per_camera": 0}},
        {"id": "plain", "cameras": ["side"], "cooldown_s": {"per_camera": 0}},
    ])
    run(hub, add_event(hub, "ev_1", NOW - 10, camera="front"), NOW)
    assert rows(hub, "ev_1")[0]["reason"] == "snoozed"
    for scope, camera, event in (("all", "side", "ev_2"), ("camera:side", "side", "ev_3"), ("rule:plain", "side", "ev_4")):
        hub.alerts.snooze(scope, NOW + 600, "kim")
        run(hub, add_event(hub, event, NOW - 10, camera=camera), NOW)
        assert rows(hub, event)[0]["reason"] == "snoozed", scope
        hub.alerts.unsnooze(scope)
    run(hub, add_event(hub, "ev_5", NOW - 10, camera="side"), NOW)
    assert rows(hub, "ev_5")[0]["reason"] is None
    hub.alerts.snooze("all", NOW - 1, "kim")  # expired: swept, no effect
    assert hub.alerts.active_snoozes(NOW) == {}


async def test_the_hourly_cap_holds_external_only_rules_sends_one_notice_and_spares_in_app(make_running):
    hub, sender = await hub_for(make_running)
    target = {"name": "slack", "secret": "alert_slack"}
    configure(hub, [{"id": "ext", "in_app": False, "cooldown_s": {"per_camera": 0}}], targets=[target], alerts={"max_per_hour": 2})
    for n in range(4):
        run(hub, add_event(hub, f"ev_{n}", NOW - 10 - n), NOW)
    assert [(r["fired"], r["reason"]) for r in rows(hub)] == [(1, None), (1, None), (0, "rate_limit"), (0, "rate_limit")]
    await hub.notifier.drain(5)  # the notice goes out through the same sender
    for _ in range(100):
        if any("rate-limited" in call[1] for call in sender.calls):
            break
        await asyncio.sleep(0.02)
    assert sum("rate-limited" in call[1] for call in sender.calls) == 1
    codes = [r["code"] for r in hub.db.all("SELECT code FROM events WHERE kind='system'")]
    assert codes.count("alerts_rate_limited") == 1

    configure(hub, [{"id": "both", "in_app": True, "cooldown_s": {"per_camera": 0}}], targets=[target], alerts={"max_per_hour": 2})
    message, to_send, _ = run(hub, add_event(hub, "ev_in_app", NOW - 4), NOW)
    assert message is not None and to_send == []  # fired for the displays; the external send is held
    deliveries = json.loads(rows(hub, "ev_in_app")[0]["deliveries"])
    assert [(d["target"], d["state"], d["error"]) for d in deliveries] == [("slack", "skipped", "rate_limit")]


async def test_several_rules_on_one_event_make_one_message_and_one_send_per_target(make_running):
    hub, _ = await hub_for(make_running)
    targets = [{"name": "slack", "secret": "alert_slack"}, {"name": "ntfy", "secret": "alert_ntfy"}]
    configure(hub, [
        {"id": "a", "labels": ["person"], "targets": ["slack"], "title": "A {what}", "cooldown_s": {"per_camera": 0}},
        {"id": "b", "targets": ["slack", "ntfy"], "title": "B {what}", "cooldown_s": {"per_camera": 0}},
    ], targets=targets)
    message, to_send, _ = run(hub, add_event(hub, "ev_1", NOW - 5), NOW)
    assert message.title == "A Person" and message.rule == "a"  # the first rule that fired
    by_rule = {r["rule_id"]: [d["target"] for d in json.loads(r["deliveries"])] for r in rows(hub)}
    assert by_rule == {"a": ["slack"], "b": ["ntfy"]}  # slack once, whichever rule got there first
    assert len(to_send) == 2


async def test_a_rule_that_newly_matches_on_a_rerun_is_a_severity_upgrade(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [
        {"id": "any", "cooldown_s": {"per_camera": 0}},
        {"id": "people_new_only", "labels": ["person"], "notify_on": ["new"], "cooldown_s": {"per_camera": 0}},
        {"id": "people_upgrade", "labels": ["person"], "notify_on": ["severity_upgrade"], "cooldown_s": {"per_camera": 0}},
    ])
    first = run(hub, add_event(hub, "ev_1", NOW - 5, analysis={"state": "done", "labels": {}, "hits": []}), NOW)
    assert [r["rule_id"] for r in rows(hub)] == ["any"] and first[0].rule == "any"
    # The analysis is replaced (a re-run, new thresholds): the person rules now match.
    hub.events.set_analysis("ev_1", {"state": "done", "labels": {"person": {"score": 0.9, "frames": 3}}, "hits": [
        {"f": 0, "k": "person", "l": "person", "s": 0.9, "b": [0.4, 0.2, 0.2, 0.6]}]}, {"person": {"score": 0.9, "frames": 3}})
    second = run(hub, hub.alerts.facts_for("ev_1"), NOW + 1)
    assert [r["rule_id"] for r in rows(hub)] == ["any", "people_upgrade"]  # "new" does not apply to a second round
    assert second[0].rule == "people_upgrade"


async def test_a_rule_with_a_zone_fires_only_for_a_detection_standing_in_it(make_running):
    hub, _ = await hub_for(make_running)
    zone = {"id": "drive", "camera_id": "front", "name": "Drive", "polygon": LOWER_HALF}
    configure(hub, [{"id": "drive", "required_zones": ["drive"], "title": "{what} in {zones}"}], zones=[zone])
    message, _, _ = run(hub, add_event(hub, "ev_in", NOW - 5), NOW)
    assert message.title == "Person in Drive"
    nothing = {"state": "done", "labels": {"person": {"score": 0.9, "frames": 3}},
               "hits": [{"f": 0, "k": "person", "l": "person", "s": 0.9, "b": [0.4, 0.05, 0.2, 0.3]}]}  # feet at y = 0.35
    assert run(hub, add_event(hub, "ev_out", NOW - 4, analysis=nothing), NOW) is None
    assert severity(hub, "ev_out") == "detection"


async def test_blinks_armed_state_reaches_the_rules(make_running):
    hub, _ = await hub_for(make_running)
    configure(hub, [{"id": "away", "armed": "armed", "cooldown_s": {"per_camera": 0}}])
    hub.camera_status["front"] = {"online": True, "battery": "ok", "armed": False}
    assert run(hub, add_event(hub, "ev_home", NOW - 5), NOW) is None
    hub.camera_status["front"]["armed"] = True
    assert run(hub, add_event(hub, "ev_away", NOW - 4), NOW)[0] is not None
    hub.camera_status.clear()  # unknown passes
    assert run(hub, add_event(hub, "ev_unknown", NOW - 3), NOW)[0] is not None
