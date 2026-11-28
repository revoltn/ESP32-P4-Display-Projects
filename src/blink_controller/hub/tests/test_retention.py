"""Pruning the share (technical approach 5.13): age per severity, then a size cap; pinned and recent stay."""

from __future__ import annotations

import asyncio
import os
import time

from conftest import VOLUME, Running

HOUR = 3600.0
DAY = 24 * HOUR


async def filed_events(running: Running, card) -> list[str]:
    """Run the simulator over the whole card; the motion events, newest first."""
    summary = await running.sim(card)
    assert summary.filed == len(card.uploads)
    return [r["id"] for r in running.hub.db.all("SELECT id FROM events WHERE kind='motion' ORDER BY ts DESC, id DESC")]


def set_ages(running: Running, now: float, ages: dict[str, float]) -> None:
    for event_id, age in ages.items():
        running.hub.db.execute("UPDATE events SET ts=? WHERE id=?", (now - age, event_id))


def files_of(running: Running, event_id: str) -> dict:
    db = running.hub.db
    clip = db.one("SELECT * FROM clips WHERE event_id=?", (event_id,))
    latest = {r["latest_still_id"] for r in db.all("SELECT latest_still_id FROM cameras")}
    stills = db.all("SELECT id, rel_path, bytes FROM stills WHERE event_id=?", (event_id,))
    return {
        "clip": running.share / clip["rel_path"],
        "src": (clip["src_path"], clip["size"]),
        "stills": [(s["id"], running.share / s["rel_path"], s["id"] in latest) for s in stills],
        "thumb": running.share / "thumbs" / f"{event_id}.webp",
        # What deleting the event frees: the clip and the stills that are no camera's latest picture.
        "frees": clip["size"] + sum(s["bytes"] for s in stills if s["id"] not in latest),
    }


def remaining(running: Running) -> set[str]:
    return {r["id"] for r in running.hub.db.all("SELECT id FROM events WHERE kind='motion'")}


def assert_gone(running: Running, before: dict) -> None:
    assert not before["clip"].exists()
    assert not before["thumb"].exists()
    for still_id, path, is_latest in before["stills"]:
        row = running.hub.db.one("SELECT event_id FROM stills WHERE id=?", (still_id,))
        if is_latest:  # a camera with no newer motion keeps showing it
            assert path.exists() and row is not None and row["event_id"] is None
        else:
            assert not path.exists() and row is None


def assert_kept(running: Running, before: dict) -> None:
    assert before["clip"].exists() and before["thumb"].exists()
    assert all(path.exists() for _, path, _ in before["stills"])


async def test_age_rule_per_severity_spares_pinned_events(running: Running, card):
    events = await filed_events(running, card)
    now = time.time()
    recent, detection_old, alert_kept, alert_old, pinned_old, *rest = events
    set_ages(running, now, {recent: 1 * HOUR, detection_old: 11 * DAY, alert_kept: 11 * DAY, alert_old: 31 * DAY,
                            pinned_old: 400 * DAY, **{e: 2 * DAY for e in rest}})
    db = running.hub.db
    db.execute("UPDATE events SET severity='alert' WHERE id IN (?, ?)", (alert_kept, alert_old))
    running.trust_proxy()
    async with running.web_client(role="admin") as admin:
        assert (await admin.patch(f"/api/v1/events/{pinned_old}", json={"pinned": True})).status_code == 200
    before = {e: files_of(running, e) for e in events}

    report = running.hub.retention.sweep(now=now)

    assert (report["by_age"], report["by_size"]) == (2, 0)  # defaults: alerts 30 days, the rest 10
    assert remaining(running) == set(events) - {detection_old, alert_old}
    for gone in (detection_old, alert_old):
        assert_gone(running, before[gone])
    for kept in (recent, alert_kept, pinned_old, *rest):
        assert_kept(running, before[kept])
    assert "retention" in {r["code"] for r in db.all("SELECT code FROM events WHERE kind='system'")}

    # The ledger keeps a tombstone: the display is not asked to send a pruned clip again.
    asked = [before[e]["src"] for e in (detection_old, alert_old)]
    answer = await asyncio.to_thread(running.link().query, VOLUME, asked)
    assert answer.missing == [] and answer.partial == {} and answer.rejected == {}
    # Date folders that became empty are removed; the camera folders stay.
    for gone in (detection_old, alert_old):
        folder = before[gone]["clip"].parent  # clips/<camera>/YYYY/MM/DD
        assert not folder.exists() or any(folder.iterdir())
        assert folder.parents[2].is_dir()  # clips/<camera>


async def test_size_cap_removes_the_oldest_down_to_90_percent(running: Running, card):
    events = await filed_events(running, card)
    now = time.time()
    # Three from the last 24 hours, the rest two to eight days old (inside the age rule).
    ages = {e: (1 + 7 * i) * HOUR if i < 3 else (i - 1) * DAY for i, e in enumerate(events)}
    set_ages(running, now, ages)
    before = {e: files_of(running, e) for e in events}
    retention = running.hub.retention
    library = retention.library_bytes()

    cap_bytes = library / 0.96  # the library is at 96 %: above the 95 % mark
    oldest_first = sorted((e for e in events if ages[e] >= DAY), key=lambda e: -ages[e])
    expected, size = [], library
    for e in oldest_first:
        if size <= cap_bytes * 0.90:
            break
        expected.append(e)
        size -= before[e]["frees"]
    assert 0 < len(expected) < len(oldest_first)
    running.hub.config.patch({"system": {"retention": {"share_cap_gb": cap_bytes / 1024**3}}}, if_match=None, actor="test")

    report = retention.sweep(now=now)
    assert (report["by_age"], report["by_size"]) == (0, len(expected))
    assert remaining(running) == set(events) - set(expected)
    assert retention.library_bytes() <= cap_bytes * 0.90
    for e in expected:
        assert_gone(running, before[e])


async def test_size_cap_never_touches_pinned_or_the_last_24_hours(running: Running, card):
    events = await filed_events(running, card)
    now = time.time()
    ages = {e: (1 + 7 * i) * HOUR if i < 3 else (i - 1) * DAY for i, e in enumerate(events)}
    set_ages(running, now, ages)
    recent = [e for e in events if ages[e] < DAY]
    oldest = max(events, key=lambda e: ages[e])
    running.hub.events.set_pinned(oldest, True)
    before = {e: files_of(running, e) for e in events}

    # A cap far below what must be kept: everything old and unpinned goes, and the hub says why it is not enough.
    tiny = running.hub.retention.library_bytes() / 4
    running.trust_proxy()
    running.hub.config.patch({"system": {"retention": {"share_cap_gb": tiny / 1024**3}}}, if_match=None, actor="test")
    async with running.web_client(role="admin") as admin:
        report = (await admin.post("/api/v1/retention/sweep")).json()
    async with running.web_client(role="viewer") as viewer:
        assert (await viewer.post("/api/v1/retention/sweep")).status_code == 403

    assert report["by_size"] == len(events) - len(recent) - 1
    assert remaining(running) == {*recent, oldest}
    for e in (*recent, oldest):
        assert_kept(running, before[e])
    codes = [r["code"] for r in running.hub.db.all("SELECT code FROM events WHERE kind='system'")]
    assert "share_over_cap" in codes


async def test_old_system_events_and_stale_uploads_are_swept(running: Running, card):
    hub = running.hub
    now = time.time()
    hub.events.record_system("test_old", "old", ts=now - 100 * DAY)
    hub.events.record_system("test_new", "new", ts=now - 1 * DAY)
    stale = running.share / "incoming" / ("0" * 32 + ".part")
    stale.write_bytes(b"left over")
    old = now - 2 * HOUR
    os.utime(stale, (old, old))
    report = hub.retention.sweep(now=now)
    codes = {r["code"] for r in hub.db.all("SELECT code FROM events WHERE kind='system'")}
    assert "test_old" not in codes and "test_new" in codes
    assert report["stale_parts"] == 1 and not stale.exists()
