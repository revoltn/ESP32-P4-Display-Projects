"""The detection stage, the detector's process, the queue order and the order of messages (N1 design 1.2)."""

from __future__ import annotations

import asyncio
import io
import json
import sys
import time
from pathlib import Path

import pytest
from PIL import Image
from websockets.asyncio.client import connect

from blink_hub import messages
from blink_hub.detect import Detection
from blink_hub.detect_worker import DetectorError, DetectorUnavailable, WorkerDetector
from blink_hub.pipeline import ClipContext, Pipeline, ordered_outbox

from conftest import DEVICE_ID, DEVICE_KEY, Running
from fake_detector import FakeDetector, crashing, walker

DOORBELL_CLIP = "08-00-00_Doorbell_001"
WORKER = Path(__file__).with_name("fake_worker.py")


async def file_clip(running: Running, card, needle: str = DOORBELL_CLIP) -> str:
    _, outcome = await running.upload(card, needle)
    await running.hub.pipeline.drain(60)
    return outcome.answer.body["event"]


def event_data(running: Running, event_id: str) -> dict:
    return json.loads(running.hub.db.scalar("SELECT data FROM events WHERE id=?", (event_id,)))


def labels(running: Running, event_id: str) -> dict[str, tuple[float, int]]:
    return {r["label"]: (r["score"], r["frames"]) for r in running.hub.db.all("SELECT * FROM event_labels WHERE event_id=?", (event_id,))}


def pipeline_state(running: Running, event_id: str):
    return running.hub.db.one("SELECT pipeline, pipeline_error FROM clips WHERE event_id=?", (event_id,))


def system_codes(running: Running) -> list[str]:
    return [r["code"] for r in running.hub.db.all("SELECT code FROM events WHERE kind='system' ORDER BY ts")]


# ---- the stage with a fake detector ---------------------------------------------------------------------


async def test_a_clip_is_labelled_and_its_best_frame_becomes_the_events_picture(make_running, card):
    fake = FakeDetector(lambda i: [walker(i), Detection("vehicle", "car", 0.9, (0.05 * i % 0.6, 0.55, 0.2, 0.2))])
    running = await make_running(detector=fake)
    event = await file_clip(running, card)
    analysis = event_data(running, event)["analysis"]
    assert analysis["state"] == "done" and analysis["detector"] == "fake-detector" and not analysis["partial"]
    assert analysis["labels"]["person"]["frames"] == len(analysis["frames"]) == len(fake.calls)
    assert set(labels(running, event)) == {"person", "vehicle"}
    assert analysis["best"]["k"] == "person" and analysis["hits"]

    stills = running.hub.db.all("SELECT * FROM stills WHERE event_id=? ORDER BY role", (event,))
    best = [s for s in stills if s["role"] == "best"]
    assert len(best) == 1 and best[0]["rel_path"].endswith("_det.jpg") and (running.share / best[0]["rel_path"]).is_file()
    assert best[0]["score"] == pytest.approx(0.92)
    assert running.hub.db.scalar("SELECT latest_still_id FROM cameras WHERE id='doorbell'") == best[0]["id"]
    assert (running.share / "thumbs" / f"{event}.webp").is_file()
    assert pipeline_state(running, event)["pipeline"] == "done"

    running.trust_proxy()
    async with running.web_client() as web:
        body = (await web.get(f"/api/v1/events/{event}")).json()
        assert {x["label"] for x in body["labels"]} == {"person", "vehicle"} and body["analysis"]["state"] == "done"
        assert len(body["stills"]) == len(stills)


async def test_a_clip_with_nothing_in_it_gets_an_analysis_and_no_labels_or_best_still(make_running, card):
    running = await make_running(detector=FakeDetector(lambda i: []))
    event = await file_clip(running, card)
    assert event_data(running, event)["analysis"]["labels"] == {} and labels(running, event) == {}
    assert not running.hub.db.all("SELECT 1 FROM stills WHERE event_id=? AND rel_path LIKE '%_det.jpg'", (event,))


async def test_detection_can_be_switched_off(make_running, card):
    fake = FakeDetector()
    running = await make_running(detector=fake)
    running.hub.config.patch({"system": {"detection": {"objects": {"enabled": False}}}}, if_match=None, actor="test")
    event = await file_clip(running, card)
    assert "analysis" not in event_data(running, event) and fake.calls == []


async def test_a_crashing_detector_fails_only_the_detection_stage(make_running, card):
    running = await make_running(detector=FakeDetector(crashing(after=2)))
    event = await file_clip(running, card)
    state = pipeline_state(running, event)
    assert state["pipeline"] == "failed" and state["pipeline_error"].startswith("detection:")
    assert event_data(running, event)["analysis"] == {"error": "crashed", "frames_done": 2}
    assert running.hub.db.scalar("SELECT COUNT(*) FROM stills WHERE event_id=?", (event,)) >= 1  # stills were made first
    assert (running.share / "thumbs" / f"{event}.webp").is_file()


async def test_the_wall_budget_keeps_what_was_seen_and_says_so(make_running, card):
    fake = FakeDetector(delay=0.9)
    running = await make_running(detector=fake)
    running.hub.config.patch({"system": {"detection": {"objects": {"budget_s": 2}}}}, if_match=None, actor="test")
    event = await file_clip(running, card, "00-10-05_Doorbell_001")  # 6 s: 12 frames planned
    analysis = event_data(running, event)["analysis"]
    assert analysis["partial"] is True and 2 <= len(analysis["frames"]) < analysis["planned"]
    assert "person" in analysis["labels"]


async def test_the_poison_guard_skips_a_clip_found_mid_analysis(make_running, card):
    fake = FakeDetector()
    running = await make_running(detector=fake)
    event = await file_clip(running, card)
    clip_id = running.hub.db.scalar("SELECT id FROM clips WHERE event_id=?", (event,))
    calls = len(fake.calls)
    # The hub died during the call: the "running" mark is all that is left.
    running.hub.events.set_analysis(event, {"state": "running", "at": 1}, {})
    running.hub.db.execute("UPDATE clips SET pipeline='pending' WHERE id=?", (clip_id,))
    assert running.hub.pipeline.enqueue_unfinished() == 1
    await running.hub.pipeline.drain(30)
    assert event_data(running, event)["analysis"] == {"skipped": "crashed"} and len(fake.calls) == calls
    # Once marked, the next start does not skip it again but analyses it.
    running.hub.db.execute("UPDATE clips SET pipeline='pending' WHERE id=?", (clip_id,))
    running.hub.pipeline.enqueue_unfinished()
    await running.hub.pipeline.drain(30)
    assert event_data(running, event)["analysis"]["state"] == "done" and len(fake.calls) > calls


async def test_no_model_means_no_labels_one_event_per_start_and_a_visible_state(make_running, card, tmp_path):
    detector = WorkerDetector(tmp_path / "models" / "absent.onnx")
    running = await make_running(detector=detector)
    first = await file_clip(running, card)
    second = await file_clip(running, card, "00-20-30_Back_Yard_001")
    for event in (first, second):
        assert event_data(running, event)["analysis"] == {"skipped": "no_model"} and labels(running, event) == {}
    assert system_codes(running).count("detector_unavailable") == 1
    running.trust_proxy()
    async with running.web_client() as web:
        system = (await web.get("/api/v1/system")).json()
        assert system["detector"]["state"] == "unavailable" and system["detector"]["reason"] == "no_model"
        assert system["detector"]["skipped"] == 2
        state = (await web.get("/api/v1/alerts/state")).json()
        assert state["detector"]["reason"] == "no_model"
        events = (await web.get("/api/v1/events", params={"kind": "system"})).json()["events"]
        assert any(e["code"] == "detector_unavailable" for e in events)


async def test_a_label_rule_does_not_fire_without_the_detector_but_a_movement_rule_does(make_running, card):
    running = await make_running(detector=FakeDetector(unavailable="no_model"))
    running.hub.config.patch({"system": {"alerts": {"max_age_s": 10_000_000}, "alert_rules": [
        {"id": "people", "labels": ["person"], "cooldown_s": {"per_camera": 0}},
        {"id": "movement", "cooldown_s": {"per_camera": 0}},
    ]}}, if_match=None, actor="test")
    event = await file_clip(running, card)
    assert [r["rule_id"] for r in running.hub.db.all("SELECT rule_id FROM alerts WHERE event_id=?", (event,))] == ["movement"]


# ---- the detector's process -----------------------------------------------------------------------------


def worker(mode: str, tmp_path: Path, once: bool = False, timeout_s: float = 5.0) -> WorkerDetector:
    command = [sys.executable, str(WORKER), mode] + ([str(tmp_path / f"{mode}.state")] if once else [])
    return WorkerDetector(None, timeout_s=timeout_s, command=command)


async def test_the_child_answers_over_the_pipe_and_is_closed_with_the_hub(tmp_path):
    detector = worker("ok", tmp_path)
    try:
        dets = await detector.detect(tmp_path / "frame.jpg")
        assert dets == [Detection("person", "person", 0.9, (0.4, 0.2, 0.2, 0.6))]
        assert (await detector.detect(tmp_path / "frame.jpg")) and detector.describe()["state"] == "ready" and detector.calls == 2
        proc = detector._proc
        assert proc is not None and proc.poll() is None
    finally:
        await detector.close()
    assert proc.poll() is not None


async def test_a_child_that_dies_fails_the_call_and_the_next_call_starts_a_new_one(tmp_path):
    detector = worker("crash", tmp_path, once=True)
    try:
        with pytest.raises(DetectorError) as err:
            await detector.detect(tmp_path / "frame.jpg")
        assert err.value.reason == "crashed" and detector.failures == 1
        assert await detector.detect(tmp_path / "frame.jpg")  # a fresh child, which now behaves
        assert detector.restarts == 1
    finally:
        await detector.close()


async def test_a_call_that_takes_too_long_kills_the_child_and_the_next_call_recovers(tmp_path):
    detector = worker("hang", tmp_path, once=True, timeout_s=0.7)
    try:
        started = time.monotonic()
        with pytest.raises(DetectorError) as err:
            await detector.detect(tmp_path / "frame.jpg")
        assert err.value.reason == "timeout" and time.monotonic() - started < 5
        assert detector._proc is None  # killed
        assert await detector.detect(tmp_path / "frame.jpg")
        assert detector.failures == 1 and detector.describe()["last_error"] == "timeout"
    finally:
        await detector.close()


async def test_a_child_that_talks_nonsense_counts_as_a_crash(tmp_path):
    detector = worker("garbage", tmp_path)
    try:
        with pytest.raises(DetectorError) as err:
            await detector.detect(tmp_path / "frame.jpg")
        assert err.value.reason == "crashed"
    finally:
        await detector.close()


async def test_missing_opencv_is_reported_once_and_stays_unavailable(tmp_path):
    detector = worker("no_opencv", tmp_path)
    with pytest.raises(DetectorUnavailable) as err:
        await detector.detect(tmp_path / "frame.jpg")
    assert err.value.reason == "no_opencv"
    assert await detector.available() == "no_opencv" and detector.describe()["state"] == "unavailable"
    await detector.close()


async def test_a_damaged_model_file_is_refused_before_any_process_starts(tmp_path):
    bad = tmp_path / "object_detection_yolox_2022nov.onnx"
    bad.write_bytes(b"not a model")
    detector = WorkerDetector(bad)
    assert await detector.available() == "bad_model" and detector._proc is None


# ---- the queue and the order of messages --------------------------------------------------------------------


class Recorder:
    name = "recorder"

    def __init__(self) -> None:
        self.seen: list[int] = []

    async def run(self, ctx: ClipContext) -> None:
        self.seen.append(ctx.clip_id)


async def test_the_newest_clip_is_processed_first(make_running):
    running = await make_running(detector=FakeDetector())
    hub = running.hub
    ids = {}
    for name, start in (("oldest", 1000.0), ("newest", 3000.0), ("middle", 2000.0)):
        cur = hub.db.execute(
            "INSERT INTO clips (volume, src_path, size, state, part_name, camera_id, start_utc, duration_s, rel_path, event_id, created_at) "
            "VALUES ('V', ?, 1, 'complete', 'p', 'front', ?, 4, ?, ?, 0)", (name, start, f"clips/front/{name}.mp4", f"ev_{name}"),
        )
        ids[name] = cur.lastrowid
    recorder = Recorder()
    queue = Pipeline(hub.settings, hub.db, hub.bus, [recorder])
    for name in ("oldest", "newest", "middle"):  # arrival order is not the processing order
        queue.enqueue(ids[name])
    task = asyncio.create_task(queue.run_forever())
    try:
        await queue.drain(10)
    finally:
        task.cancel()
    assert recorder.seen == [ids["newest"], ids["middle"], ids["oldest"]]


def test_the_outbox_sends_still_then_event_update_then_alert_without_repeats():
    outbox = [
        messages.AlertMsg(camera="c", kind="motion", ts=1, event="e"),
        messages.EventUpdatedMsg(event="e", change="stills"),
        messages.StillMsg(camera="c", etag="old"),
        messages.EventUpdatedMsg(event="e", change="analysis"),
        messages.EventUpdatedMsg(event="e", change="stills"),
        messages.StillMsg(camera="c", etag="new"),
        messages.StillMsg(camera="d", etag="other"),
    ]
    got = [(m.t, getattr(m, "etag", None) or getattr(m, "change", None) or m.event) for m in ordered_outbox(outbox)]
    assert got == [("still", "new"), ("still", "other"), ("event_updated", "stills"), ("event_updated", "analysis"), ("alert", "e")]


async def collect(ws, until, timeout: float = 20.0) -> list[dict]:
    got: list[dict] = []
    loop = asyncio.get_running_loop()
    deadline = loop.time() + timeout
    while not until(got):
        remaining = deadline - loop.time()
        if remaining <= 0:
            raise AssertionError(f"timed out; received {[m.get('t') for m in got]}")
        got.append(json.loads(await asyncio.wait_for(ws.recv(), remaining)))
    return got


async def test_a_filed_clip_is_announced_in_order_on_both_sockets_and_the_banner_picture_is_served(make_running, card):
    running = await make_running(detector=FakeDetector())
    running.hub.config.patch({"system": {"alerts": {"max_age_s": 10_000_000}, "alert_rules": [
        {"id": "people", "labels": ["person"], "title": "{what} at {camera}", "cooldown_s": {"per_camera": 0}},
    ]}}, if_match=None, actor="test")
    running.trust_proxy("127.0.0.1/32")
    web_url = f"ws://127.0.0.1:{running.servers.web_port}/api/v1/ws"
    dev_url = f"ws://127.0.0.1:{running.servers.device_port}/api/v1/device/ws"
    async with connect(web_url, additional_headers={"Remote-User": "kim", "Remote-Role": "viewer"}, proxy=None) as page:
        async with connect(dev_url, additional_headers={"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}, proxy=None) as display:
            await page.recv()
            await display.recv()
            _, outcome = await running.upload(card, DOORBELL_CLIP)
            event = outcome.answer.body["event"]
            to_page = await collect(page, lambda got: any(m["t"] == "alert" for m in got))
            to_display = await collect(display, lambda got: any(m["t"] == "alert" for m in got))

    order = [m["t"] for m in to_page]
    assert order.index("event") < order.index("still") < order.index("event_updated") < order.index("alert") == len(order) - 1
    assert [m["t"] for m in to_display if m["t"] != "config_changed"] == ["event", "still", "alert"]  # event_updated is for web pages only
    assert order.count("still") == 1  # the stills stage's picture and the detector's are one message
    assert [m["change"] for m in to_page if m["t"] == "event_updated"] == ["stills", "analysis"]

    alert = to_display[-1]
    assert alert["camera"] == "doorbell" and alert["kind"] == "motion" and alert["event"] == event
    assert alert["label"] == "person" and alert["title"] == "Person at Doorbell" and alert["rule"] == "people"
    assert alert["etag"] == next(m for m in to_display if m["t"] == "still")["etag"]
    assert len(json.dumps(alert, separators=(",", ":"))) < 600 and all(len(k) < 24 for k in alert)

    async with running.device_client() as dev:
        cams = {c["id"]: c for c in (await dev.get("/api/v1/cameras")).json()["cameras"]}
        assert cams["doorbell"]["last_alert"] == {"event": event, "ts": alert["ts"], "label": "person", "title": "Person at Doorbell"}
        assert cams["doorbell"]["armed"] is None
        got = await dev.get(f"/api/v1/events/{event}/still")
        assert got.status_code == 200 and got.headers["content-type"] == "image/jpeg"
        assert Image.open(io.BytesIO(got.content)).size == (320, 180)
        assert got.headers["etag"].strip('"') == alert["etag"]
        assert (await dev.get(f"/api/v1/events/{event}/still", headers={"If-None-Match": got.headers["etag"]})).status_code == 304
        assert (await dev.get("/api/v1/events/ev_nothing/still")).status_code == 404


async def test_a_replaced_clip_runs_again_and_alerts_once(make_running, card):
    from test_ingest import crc32_bytes, put_raw

    fake = FakeDetector()
    running = await make_running(detector=fake)
    running.hub.config.patch({"system": {"alerts": {"max_age_s": 10_000_000}, "alert_rules": [
        {"id": "people", "labels": ["person"], "cooldown_s": {"per_camera": 0}}]}}, if_match=None, actor="test")
    early = card.find("14-30-00_Front_002")
    whole = card.find("14-30-00_Front_001")
    early_bytes = card.file(early["path"]).read_bytes()
    first = await put_raw(running, {"path": whole["path"], "size": len(early_bytes), "crc32": crc32_bytes(early_bytes)}, early_bytes)
    await running.hub.pipeline.drain(60)
    calls = len(fake.calls)
    second = await put_raw(running, whole, card.file(whole["path"]).read_bytes())
    await running.hub.pipeline.drain(60)
    assert second.json()["status"] == "replaced" and second.json()["event"] == first.json()["event"]
    assert len(fake.calls) > calls  # looked at again
    event = first.json()["event"]
    assert running.hub.db.scalar("SELECT COUNT(*) FROM alerts WHERE event_id=?", (event,)) == 1
    assert running.hub.db.scalar("SELECT COUNT(*) FROM stills WHERE event_id=? AND role='best'", (event,)) == 1
    assert running.hub.db.scalar("SELECT COUNT(*) FROM event_labels WHERE event_id=?", (event,)) == 1
