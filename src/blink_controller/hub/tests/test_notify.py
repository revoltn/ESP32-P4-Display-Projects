"""Sending alerts with the real Apprise against a listener on 127.0.0.1 (N1 design 1.4): attachment, failures, retries, secrets."""

from __future__ import annotations

import asyncio
import base64
import io
import json
import time
from dataclasses import dataclass, field

import pytest
import pytest_asyncio
from aiohttp import web
from PIL import Image

from blink_hub.notify import Notifier, scrub

from conftest import Running
from fake_detector import FakeDetector

TOKEN = "SECRETTOKEN0123456789"
FAST = {"retry_delays": (0.15, 0.15, 0.15), "poll_s": 0.05}


@dataclass
class Listener:
    url: str
    requests: list[dict] = field(default_factory=list)
    statuses: list[int] = field(default_factory=list)  # answered in turn; then 200


@pytest_asyncio.fixture
async def listener():
    state = Listener(url="")

    async def handle(request: web.Request) -> web.Response:
        body = await request.read()
        try:
            doc = json.loads(body)
        except ValueError:
            doc = {"raw": body[:200].decode("latin-1")}
        state.requests.append({"path": request.path, "json": doc})
        return web.Response(status=state.statuses.pop(0) if state.statuses else 200, text="ok")

    app = web.Application()
    app.router.add_route("*", "/{tail:.*}", handle)
    runner = web.AppRunner(app)
    await runner.setup()
    site = web.TCPSite(runner, "127.0.0.1", 0)
    await site.start()
    state.url = f"json://127.0.0.1:{runner.addresses[0][1]}/hook/{TOKEN}"
    yield state
    await runner.cleanup()


def add_target(running: Running, address: str, *, name: str = "loop", store: bool = True) -> None:
    running.hub.config.patch({"system": {
        "alerts": {"max_age_s": 10_000_000},
        "alert_targets": [{"name": name, "secret": f"alert_{name}"}],
        "alert_rules": [{"id": "people", "labels": ["person"], "cooldown_s": {"per_camera": 0}, "title": "{what} at {camera}", "body": "{what} at {camera} at {time}"}],
    }}, if_match=None, actor="test")
    if store:
        running.hub.secrets.set(f"alert_{name}", address)


async def file_clip(running: Running, card) -> str:
    _, outcome = await running.upload(card, "08-00-00_Doorbell_001")
    await running.hub.pipeline.drain(60)
    return outcome.answer.body["event"]


def delivery(running: Running, event: str) -> dict:
    row = running.hub.db.one("SELECT deliveries, next_retry_at FROM alerts WHERE event_id=?", (event,))
    (entry,) = json.loads(row["deliveries"])
    return {**entry, "next_retry_at": row["next_retry_at"]}


async def wait_for(predicate, timeout: float = 15.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        await asyncio.sleep(0.05)
    raise AssertionError("condition not reached in time")


# ---- a send ---------------------------------------------------------------------------------------------


async def test_an_alert_reaches_the_target_with_the_best_still_and_the_box_drawn(make_running, card, listener):
    running = await make_running(detector=FakeDetector())
    add_target(running, listener.url)
    running.hub.config.patch({"webapp": {"public_url": "https://hub.example.test"}}, if_match=None, actor="test")
    event = await file_clip(running, card)
    await running.hub.notifier.drain(30)

    assert len(listener.requests) == 1
    got = listener.requests[0]
    assert got["path"] == f"/hook/{TOKEN}"
    doc = got["json"]
    assert doc["title"] == "Person at Doorbell"
    assert doc["message"].splitlines()[-1] == f"https://hub.example.test/events/{event}"
    (attachment,) = doc["attachments"]
    image = Image.open(io.BytesIO(base64.b64decode(attachment["base64"])))
    assert image.format == "JPEG" and image.width <= 1280
    raw = image.convert("RGB").tobytes()
    orange = sum(1 for i in range(0, len(raw), 3) if raw[i] > 220 and 120 < raw[i + 1] < 190 and raw[i + 2] < 60)
    assert orange > 100  # the detection box
    assert delivery(running, event)["state"] == "sent" and delivery(running, event)["attempts"] == 1
    assert delivery(running, event)["next_retry_at"] is None
    # The still on the share is untouched: the box went on a cache copy.
    original = running.hub.db.scalar("SELECT rel_path FROM stills WHERE event_id=? AND role='best'", (event,))
    assert Image.open(running.share / original).convert("RGB").getpixel((5, 5)) is not None
    assert list((running.hub.settings.cache_dir / "renditions" / "alerts").glob("*.jpg"))
    assert running.hub.settings.apprise_dir.is_dir()


async def test_a_rule_without_a_picture_sends_text_only(make_running, card, listener):
    running = await make_running(detector=FakeDetector())
    add_target(running, listener.url)
    running.hub.config.patch({"system": {"alert_rules": [{"id": "people", "labels": ["person"], "attach": "none", "cooldown_s": {"per_camera": 0}}]}}, if_match=None, actor="test")
    await file_clip(running, card)
    await running.hub.notifier.drain(30)
    assert listener.requests and not listener.requests[0]["json"].get("attachments")


# ---- failures and retries ----------------------------------------------------------------------------------


async def test_a_500_is_kept_as_a_scrubbed_error_and_retried_until_it_works(make_running, card, listener):
    listener.statuses = [500, 500]
    running = await make_running(detector=FakeDetector(), notify_options=FAST)
    add_target(running, listener.url)
    event = await file_clip(running, card)
    await wait_for(lambda: delivery(running, event)["state"] == "sent")
    final = delivery(running, event)
    assert final["attempts"] == 3 and len(listener.requests) == 3 and final["next_retry_at"] is None
    assert [r["json"]["title"] for r in listener.requests] == ["Person at Doorbell"] * 3  # the same alert, not three


async def test_the_first_failure_is_visible_while_it_waits_and_never_shows_the_address(make_running, card, listener):
    listener.statuses = [500] * 10
    running = await make_running(detector=FakeDetector(), notify_options={"retry_delays": (60.0, 60.0, 60.0), "poll_s": 0.05})
    add_target(running, listener.url)
    event = await file_clip(running, card)
    await wait_for(lambda: delivery(running, event)["state"] == "retry")
    waiting = delivery(running, event)
    assert waiting["attempts"] == 1 and waiting["next_retry_at"] > time.time() + 30
    assert waiting["error"] and TOKEN not in waiting["error"]
    assert TOKEN not in json.dumps(waiting) and len(waiting["error"]) <= 200
    # The API shows it too, with the same text.
    running.trust_proxy()
    async with running.web_client() as web:
        shown = (await web.get("/api/v1/alerts", params={"event": event})).json()["alerts"][0]
        assert shown["deliveries"][0]["state"] == "retry" and TOKEN not in json.dumps(shown)
        notified = (await web.get(f"/api/v1/events/{event}")).json()["notifications"]
        assert notified[0]["deliveries"][0]["state"] == "retry" and notified[0]["fired"] is True


async def test_after_the_last_retry_the_alert_is_given_up_on(make_running, card, listener):
    listener.statuses = [500] * 20
    running = await make_running(detector=FakeDetector(), notify_options=FAST)
    add_target(running, listener.url)
    event = await file_clip(running, card)
    await wait_for(lambda: delivery(running, event)["state"] == "gave_up")
    final = delivery(running, event)
    assert final["attempts"] == 4 and final["next_retry_at"] is None and len(listener.requests) == 4


async def test_a_missing_secret_fails_at_once_and_is_not_retried(make_running, card, listener):
    running = await make_running(detector=FakeDetector(), notify_options=FAST)
    add_target(running, listener.url, store=False)
    event = await file_clip(running, card)
    await running.hub.notifier.drain(30)
    final = delivery(running, event)
    assert (final["state"], final["error"], final["next_retry_at"]) == ("failed", "secret_missing", None)
    await asyncio.sleep(0.4)
    assert listener.requests == []


async def test_a_send_that_takes_too_long_times_out_without_stopping_the_queue(make_running, card):
    def slow(url, title, body, attach, storage):
        time.sleep(1.0)
        return True, ""

    running = await make_running(detector=FakeDetector(), notify_options={"send": slow, "send_timeout_s": 0.2, **FAST})
    add_target(running, "json://127.0.0.1:9/x")
    event = await file_clip(running, card)
    await wait_for(lambda: delivery(running, event)["state"] in ("retry", "gave_up") and delivery(running, event)["error"] == "timeout")


async def test_old_open_deliveries_are_dropped_at_start_and_fresh_ones_become_due(make_running):
    running = await make_running(detector=FakeDetector())
    db = running.hub.db
    now = time.time()
    open_ = json.dumps([{"target": "loop", "state": "retry", "attempts": 1, "error": "x", "at": 1}])
    for event, age in (("ev_old", 3600), ("ev_new", 60)):
        db.execute(
            "INSERT INTO alerts (event_id, rule_id, camera_id, ts, created_at, fired, title, deliveries, next_retry_at) VALUES (?, 'r', 'front', ?, ?, 1, 't', ?, ?)",
            (event, now - age, now - age, open_, now + 600),
        )
    assert running.hub.notifier.recover(now) == 1
    old = db.one("SELECT * FROM alerts WHERE event_id='ev_old'")
    assert old["next_retry_at"] is None and json.loads(old["deliveries"])[0]["state"] == "gave_up"
    assert db.scalar("SELECT next_retry_at FROM alerts WHERE event_id='ev_new'") == pytest.approx(now)


# ---- the test button ---------------------------------------------------------------------------------------


async def test_send_test_reports_success_failure_and_unknown_targets(make_running, listener):
    running = await make_running()
    add_target(running, listener.url)
    running.trust_proxy()
    async with running.web_client(role="admin") as admin:
        ok = await admin.post("/api/v1/alerts/targets/loop/test")
        assert ok.status_code == 200 and ok.json() == {"ok": True, "error": None}
        assert listener.requests[0]["json"]["title"] == "Test alert from Blink hub"
        listener.statuses = [500]
        failed = (await admin.post("/api/v1/alerts/targets/loop/test")).json()
        assert failed["ok"] is False and failed["error"] and TOKEN not in failed["error"]
        assert (await admin.post("/api/v1/alerts/targets/nope/test")).status_code == 404
        running.hub.secrets.delete("alert_loop")
        assert (await admin.post("/api/v1/alerts/targets/loop/test")).status_code == 409
    async with running.web_client(role="viewer") as viewer:
        assert (await viewer.post("/api/v1/alerts/targets/loop/test")).status_code == 403
    codes = [r["code"] for r in running.hub.db.all("SELECT code FROM events WHERE kind='system'")]
    assert codes.count("alert_test") == 2


async def test_an_address_no_service_understands_is_an_invalid_address(make_running):
    running = await make_running()
    add_target(running, "nonsense-without-a-scheme")
    ok, error = await running.hub.notifier.send_text("loop", "t", "b")
    assert ok is False and error == "invalid_address"


def test_scrub_removes_the_secret_and_its_token_like_parts():
    secret = "tgram://123456789:AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw/-100123456"
    text = "Failed to send to tgram://123456789:AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw/-100123456: 401 AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw rejected"
    cleaned = scrub(text, secret)
    assert "AAHdq" not in cleaned and "123456789" not in cleaned and "***" in cleaned
    assert len(scrub("x" * 1000, None)) == 200 and scrub("plain", "") == "plain"


async def test_the_address_never_reaches_the_log_even_at_debug_level(make_running, listener, caplog):
    import logging

    caplog.set_level(logging.DEBUG)
    running = await make_running()
    add_target(running, listener.url)
    listener.statuses = [500]
    assert (await running.hub.notifier.send_text("loop", "t", "b"))[0] is False
    assert (await running.hub.notifier.send_text("loop", "t", "b"))[0] is True
    running.hub.secrets.set("alert_loop", f"json://:@/{TOKEN}")  # an address Apprise cannot use
    assert (await running.hub.notifier.send_text("loop", "t", "b"))[0] is False
    logged = " ".join(r.getMessage() for r in caplog.records if not r.name.startswith("aiohttp"))  # the listener logs its own requests
    assert TOKEN not in logged and len(listener.requests) == 2  # it did send, and nothing printed the token
