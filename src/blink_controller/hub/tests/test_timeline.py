"""GET /timeline: the compact rows behind the web app's timeline page (FR-WEB-18 to 25)."""

from __future__ import annotations

import time

import pytest
import yaml

import export_contract
from blink_hub import events as event_store
from blink_hub.db import dumps

from conftest import Running

T0 = 1_795_000_000.0  # a fixed instant; the rows below are placed around it


def add_event(running: Running, event_id: str, *, ts: float, end: float | None = None, camera: str | None = "front",
              kind: str = "motion", source: str = "clip", labels: dict[str, float] | None = None,
              alerts: list[tuple[str, int, str]] = (), thumb: bool = False, clip: bool = False,
              analysis: dict | None = None) -> None:
    db = running.hub.db
    clip_id = None
    if clip:
        cur = db.execute(
            "INSERT INTO clips (volume, src_path, size, state, part_name, camera_id, duration_s, rel_path, created_at) "
            "VALUES ('V', ?, 1, 'complete', 'p', ?, ?, ?, ?)",
            (f"src/{event_id}.mp4", camera, (end - ts) if end else None, f"clips/{event_id}.mp4", time.time()),
        )
        clip_id = cur.lastrowid
    data = {"analysis": analysis} if analysis is not None else {}
    db.execute(
        "INSERT INTO events (id, ts, end_ts, created_at, kind, source, camera_id, clip_id, severity, thumb, data) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        (event_id, ts, end, time.time(), kind, source, camera, clip_id, None if kind == "system" else "detection",
         1 if thumb else 0, dumps(data)),
    )
    for label, score in (labels or {}).items():
        db.execute("INSERT INTO event_labels (event_id, label, score, frames) VALUES (?, ?, ?, 2)", (event_id, label, score))
    for rule, fired, title in alerts:
        db.execute(
            "INSERT INTO alerts (event_id, rule_id, camera_id, ts, created_at, fired, reason, label, title) VALUES (?, ?, ?, ?, ?, ?, ?, NULL, ?)",
            (event_id, rule, camera, ts, ts + 5, fired, None if fired else "cooldown", title),
        )


async def get(running: Running, role: str = "viewer", **params):
    async with running.web_client(role=role) as web:
        return await web.get("/api/v1/timeline", params=params)


@pytest.fixture
async def filled(running: Running) -> Running:
    running.trust_proxy()
    add_event(running, "before", ts=T0 - 3600, end=T0 - 3590)                       # ends before the range
    add_event(running, "reaches", ts=T0 - 20, end=T0 + 10, clip=True, thumb=True)    # starts before, reaches in
    add_event(running, "plain", ts=T0 + 100, end=T0 + 112, camera="side", analysis={"state": "done"})
    add_event(running, "person", ts=T0 + 200, end=T0 + 210, labels={"person": 0.91, "vehicle": 0.55},
              analysis={"state": "done"}, alerts=[("people", 0, "Held back")])
    add_event(running, "alerted", ts=T0 + 300, end=T0 + 330, camera="back_yard", labels={"animal": 0.7},
              alerts=[("any", 0, "Held first"), ("animals", 1, "Animal at Back yard"), ("later", 1, "Second title")])
    add_event(running, "press", ts=T0 + 400, kind="doorbell", source="push", camera="doorbell")
    add_event(running, "skipped", ts=T0 + 500, end=T0 + 504, analysis={"skipped": "no_model"})
    add_event(running, "sys", ts=T0 + 600, kind="system", source="system", camera=None)
    add_event(running, "after", ts=T0 + 3600, end=T0 + 3610)                        # starts at the end: excluded
    return running


async def test_rows_overlap_the_range_newest_first_with_the_colour_inputs(filled):
    res = await get(filled, **{"from": str(T0), "to": str(T0 + 3600)})
    assert res.status_code == 200
    body = res.json()
    assert (body["since"], body["until"], body["truncated"], body["cap"]) == (T0, T0 + 3600, False, event_store.TIMELINE_CAP)
    assert body["timezone"] == "Australia/Brisbane" and abs(body["now"] - time.time()) < 60
    rows = {e["id"]: e for e in body["events"]}
    assert [e["id"] for e in body["events"]] == ["skipped", "press", "alerted", "person", "plain", "reaches"]
    assert body["counts"] == {"front": 3, "side": 1, "back_yard": 1, "doorbell": 1}

    reaches = rows["reaches"]
    assert (reaches["start"], reaches["end"], reaches["clip"], reaches["thumb"]) == (T0 - 20, T0 + 10, True, True)
    assert reaches["analysis"] == "none" and reaches["labels"] == [] and reaches["alert"] is False and reaches["title"] is None

    # Labels strongest first; a held-back match is not an alert.
    person = rows["person"]
    assert person["labels"] == [{"label": "person", "score": 0.91}, {"label": "vehicle", "score": 0.55}]
    assert (person["alert"], person["title"], person["analysis"]) == (False, None, "done")
    # A fired alert gives the green: the first fired rule's title is the one shown.
    alerted = rows["alerted"]
    assert (alerted["alert"], alerted["title"], alerted["camera"]) == (True, "Animal at Back yard", "back_yard")
    # A doorbell press from push: no clip, no length.
    press = rows["press"]
    assert (press["kind"], press["source"], press["start"], press["end"], press["clip"]) == ("doorbell", "push", T0 + 400, T0 + 400, False)
    assert rows["skipped"]["analysis"] == "skipped" and rows["plain"]["analysis"] == "done"


async def test_iso_times_order_asc_and_limit(filled):
    body = (await get(filled, **{"from": "2026-11-18T11:06:40Z", "to": str(T0 + 3600), "order": "asc", "limit": "2"})).json()
    assert body["since"] == T0
    assert [e["id"] for e in body["events"]] == ["reaches", "plain"] and body["truncated"] is True
    assert sum(body["counts"].values()) == 6  # the counts cover the whole range, not the cut


async def test_the_cap_keeps_the_newest_and_says_it_cut(filled, monkeypatch):
    monkeypatch.setattr(event_store, "TIMELINE_CAP", 3)
    body = (await get(filled, **{"from": str(T0), "to": str(T0 + 3600)})).json()
    assert body["cap"] == 3 and body["truncated"] is True
    assert [e["id"] for e in body["events"]] == ["skipped", "press", "alerted"]
    body = (await get(filled, **{"from": str(T0 + 250), "to": str(T0 + 3600)})).json()
    assert body["truncated"] is False and len(body["events"]) == 3


async def test_cameras_filter_repeated_or_comma_separated(filled):
    async with filled.web_client(role="viewer") as web:
        base = {"from": str(T0), "to": str(T0 + 3600)}
        one = (await web.get("/api/v1/timeline", params={**base, "camera": "side"})).json()
        assert [e["id"] for e in one["events"]] == ["plain"] and one["counts"] == {"side": 1}
        two = (await web.get("/api/v1/timeline", params={**base, "camera": "side,doorbell"})).json()
        rep = (await web.get("/api/v1/timeline", params=[*base.items(), ("camera", "side"), ("camera", "doorbell")])).json()
        assert [e["id"] for e in two["events"]] == [e["id"] for e in rep["events"]] == ["press", "plain"]
        assert (await web.get("/api/v1/timeline", params={**base, "camera": "ghost"})).json()["events"] == []


async def test_default_range_is_the_last_day(running: Running):
    running.trust_proxy()
    now = time.time()
    add_event(running, "recent", ts=now - 600, end=now - 590)
    add_event(running, "old", ts=now - 2 * 86400, end=now - 2 * 86400 + 5)
    body = (await get(running)).json()
    assert [e["id"] for e in body["events"]] == ["recent"]
    assert body["until"] - body["since"] == pytest.approx(86400) and abs(body["until"] - now) < 60


async def test_viewers_may_read_it_and_bad_ranges_are_refused(filled):
    assert (await get(filled, role="viewer")).status_code == 200
    assert (await get(filled, role="admin")).status_code == 200
    assert (await get(filled, role=None)).status_code == 403  # an identity without a role
    async with filled.web_client(role=None, user=None) as anon:
        assert (await anon.get("/api/v1/timeline")).status_code == 401
    bad = await get(filled, **{"from": str(T0), "to": str(T0)})
    assert (bad.status_code, bad.json()["error"]) == (400, "bad_range")
    too_long = await get(filled, **{"from": str(T0), "to": str(T0 + 31 * 86400 + 1)})
    assert (too_long.status_code, too_long.json()["error"]) == (400, "bad_range")
    assert (await get(filled, **{"from": str(T0), "to": str(T0 + 31 * 86400)})).status_code == 200
    assert (await get(filled, **{"from": "yesterday"})).json()["error"] == "bad_time"
    assert (await get(filled, limit="0")).status_code == 422
    assert (await get(filled, order="sideways")).status_code == 422


async def test_the_query_walks_an_index(filled):
    db = filled.hub.db
    clause = "e.kind IN ('motion', 'doorbell') AND e.ts < ? AND e.ts >= ? AND COALESCE(e.end_ts, e.ts) >= ?"
    plan = " ".join(r["detail"] for r in db.all(f"EXPLAIN QUERY PLAN SELECT e.id FROM events e WHERE {clause} ORDER BY e.ts DESC", (T0, T0, T0)))
    assert "USING INDEX events_kind" in plan or "USING INDEX events_ts" in plan, plan
    plan = " ".join(r["detail"] for r in db.all(
        "EXPLAIN QUERY PLAN SELECT 1 FROM alerts a WHERE a.event_id = ? AND a.fired = 1", ("x",)))
    assert "USING INDEX" in plan, plan


def test_the_contract_types_the_answer():
    spec = yaml.safe_load(export_contract.render()["web-api.openapi.yaml"])
    op = spec["paths"]["/api/v1/timeline"]["get"]
    assert op["responses"]["200"]["content"]["application/json"]["schema"] == {"$ref": "#/components/schemas/TimelineResponse"}
    schemas = spec["components"]["schemas"]
    assert set(schemas["TimelineResponse"]["required"]) >= {"since", "until", "truncated", "events", "counts"}
    assert set(schemas["TimelineEvent"]["properties"]) == {
        "id", "camera", "start", "end", "kind", "source", "labels", "analysis", "alert", "title", "thumb", "clip"}
    assert {p["name"] for p in op["parameters"]} == {"from", "to", "camera", "order", "limit"}
