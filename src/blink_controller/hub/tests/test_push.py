"""Blink push (spike H4) on the hub's side, against the fake Blink server and a scripted stand-in child.

Nothing here reaches Blink or Google: the REST calls go to tests/fake_blink.py on 127.0.0.1, the push child
is tests/fake_push_child.py (no network at all), and a fixture fails any test that connects elsewhere.
"""

from __future__ import annotations

import asyncio
import json
import sys
import time
from pathlib import Path

import pytest
import pytest_asyncio
from yarl import URL

from blink_hub import blink_guard, push as push_module
from blink_hub.blink import BlinkUnavailable
from blink_hub.blink_cloud import CloudBlink
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import Running, make_settings
from fake_blink import ACCOUNT, CLIENT
from fake_detector import FakeDetector
from test_blink_cloud import fake, local_client_class, make_cloud, no_outside_network, sign_in  # noqa: F401

CHILD = str(Path(__file__).with_name("fake_push_child.py"))
REST = "https://rest-prde.immedia-semi.com"
UPDATE = f"{REST}/clients/720202/update"
NOTIFY = f"{REST}/api/v2/notification"

PRESS = {
    "t": "push", "id": "a1", "dup": False, "reject": None, "category": "media", "event_type": "button_press",
    "kind": "doorbell_press", "sent_ago": 1.5, "camera": {"network_id": "45001", "camera_id": "700001"},
    "account_id": str(ACCOUNT), "tier": "prsg", "receipt": None,
}
MOTION = {**PRESS, "id": "m1", "event_type": "pir", "kind": "camera_motion", "camera": {"network_id": "45001", "camera_id": "600001"}}
UP = [{"t": "status", "state": "registering"}, {"t": "token", "token": "fcm-token-for-tests"}, {"t": "status", "state": "connected"}]


async def until(predicate, timeout: float = 8.0) -> None:
    end = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < end, "condition not met in time"
        await asyncio.sleep(0.02)


# ---- the guard -----------------------------------------------------------------------------------------


@pytest.mark.parametrize("url", [UPDATE, f"{REST}/api/v4/clients/9/update", NOTIFY, f"{REST}/api/v3/notification/"])
def test_the_push_paths_stay_forbidden_when_the_switches_are_off(url):
    for allow in (False,):
        with pytest.raises(blink_guard.ForbiddenRequest, match="both push switches"):
            blink_guard.check_allowed("POST", URL(url), allow_push=allow)
    with pytest.raises(blink_guard.ForbiddenRequest):
        blink_guard.check_allowed("POST", URL(url))  # the default is closed
    with pytest.raises(blink_guard.ForbiddenRequest):
        blink_guard.check_allowed("GET", URL(url))


@pytest.mark.parametrize("url", [UPDATE, NOTIFY])
def test_with_both_switches_on_exactly_those_two_paths_open_for_post_only(url):
    blink_guard.check_allowed("POST", URL(url), allow_push=True)
    for method in ("GET", "PUT", "DELETE"):
        with pytest.raises(blink_guard.ForbiddenRequest):
            blink_guard.check_allowed(method, URL(url), allow_push=True)


@pytest.mark.parametrize(
    "method, url",
    [
        ("POST", "https://api.oauth.blink.com/oauth/v2/signin"),
        ("POST", f"{REST}/api/v1/accounts/1/networks/2/sync_modules/3/local_storage/manifest/request"),
        ("POST", f"{REST}/api/v1/accounts/1/networks/2/sync_modules/3/local_storage/format"),
        ("POST", f"{REST}/accounts/1/networks/2/cameras/3/delete"),
        ("DELETE", f"{REST}/api/v1/x"),
        ("POST", "https://example.com/clients/1/update"),
        ("POST", "http://rest-prde.immedia-semi.com/clients/1/update"),
    ],
)
def test_everything_else_stays_closed_even_with_both_switches_on(method, url):
    with pytest.raises(blink_guard.ForbiddenRequest):
        blink_guard.check_allowed(method, URL(url), allow_push=True)


async def test_with_the_switches_off_the_calls_do_not_leave_even_through_the_client(make_cloud, fake):  # noqa: F811
    cloud = await make_cloud(push_gate=lambda: False)
    await sign_in(cloud)
    before = len(fake.requests)
    with pytest.raises(BlinkUnavailable) as err:
        await cloud.push_register("tok")
    assert err.value.reason == "not_allowed"
    with pytest.raises(BlinkUnavailable):
        await cloud.push_acknowledge({"return_receipt": "true", "unique_id": "u"})
    # and the guard in the HTTP session refuses a call made straight on the vendored client
    with pytest.raises(blink_guard.ForbiddenRequest):
        await cloud._client.associate_push_token("tok", str(CLIENT))
    assert len(fake.requests) == before and cloud.requests.refused == 1


# ---- which Blink client id the call uses ------------------------------------------------------------------


async def update_calls(fake):
    return [r for r in fake.requests if r["method"] == "POST" and r["path"].endswith("/update") and "/clients/" in r["path"]]


async def test_a_plain_number_header_is_used_for_the_path_and_the_header(make_cloud, fake):  # noqa: F811
    cloud = await make_cloud(push_gate=lambda: True)
    await sign_in(cloud)
    info = await cloud.push_register("fcm-token-for-tests")
    (call,) = await update_calls(fake)
    assert call["path"] == f"/clients/{CLIENT}/update" and call["client_id_header"] == str(CLIENT)
    assert json.loads(call["body"])["notification_key"] == "fcm-token-for-tests"
    assert info["source"] == "header"


async def test_an_odd_header_of_a_conservative_form_is_used_for_push_and_logged_by_shape_only(make_cloud, fake, caplog):  # noqa: F811
    uuid = "3f1c2a8e-5b7d-4c11-9e0a-2b6d8f4c7a90"
    fake.client_id_header = uuid
    cloud = await make_cloud(push_gate=lambda: True)
    with caplog.at_level("INFO"):
        await sign_in(cloud)
        await cloud.home()  # a second read inside the hour: no second line
    lines = [r.getMessage() for r in caplog.records if "Client-Id header is" in r.getMessage()]
    assert lines == [
        "Blink home screen: Client-Id header is digits+hex letters+hyphen, 36 chars, groups 8-4-4-4-12 "
        "(not a plain number), differs from the account client id"
    ]
    assert uuid not in caplog.text
    assert cloud.push_context()["header_shape"] == "digits+hex letters+hyphen, 36 chars, groups 8-4-4-4-12"
    assert cloud.push_context()["account_shape"] == "digits, 6 chars" and cloud.push_context()["same"] is False
    await cloud.push_register("tok")
    (call,) = await update_calls(fake)
    assert call["path"] == f"/clients/{uuid}/update"  # auto: the header form first
    # the other source can be forced (BLINK_HUB_PUSH_CLIENT_ID=account)
    await cloud.push_register("tok", "account")
    assert (await update_calls(fake))[-1]["path"] == f"/clients/{CLIENT}/update"


async def test_a_header_that_is_not_conservative_falls_back_to_the_account_client_id(make_cloud, fake):  # noqa: F811
    fake.client_id_header = "not usable!"
    cloud = await make_cloud(push_gate=lambda: True)
    await sign_in(cloud)
    assert cloud._client.header_client_id is None
    assert (await cloud.push_register("tok"))["source"] == "account"
    assert (await update_calls(fake))[0]["path"] == f"/clients/{CLIENT}/update"


async def test_with_no_usable_client_id_the_failure_says_so_with_shapes_only(make_cloud, fake):  # noqa: F811
    fake.client_id_header = "not usable!"
    cloud = await make_cloud(push_gate=lambda: True)
    await sign_in(cloud)
    cloud._client.auth.state.pop("client_id")
    with pytest.raises(BlinkUnavailable) as err:
        await cloud.push_register("tok")
    assert err.value.reason == "no_client_id"
    text = str(err.value)
    assert text.startswith("push: no usable Blink client id (home-screen header: lowercase+other characters, 11 chars")
    assert "not usable" not in text and await update_calls(fake) == []


async def test_blink_refusing_the_registration_is_a_plain_reason(make_cloud, fake):  # noqa: F811
    fake.push_update_status = 404
    cloud = await make_cloud(push_gate=lambda: True)
    await sign_in(cloud)
    with pytest.raises(BlinkUnavailable) as err:
        await cloud.push_register("tok")
    assert err.value.reason == "blink_refused" and "HTTP 404" in str(err.value) and "header" in str(err.value)
    assert len(await update_calls(fake)) == 1  # never replayed


# ---- the service in a running hub ------------------------------------------------------------------------------


@pytest_asyncio.fixture
async def make_push_hub(tmp_path, fake, monkeypatch):  # noqa: F811
    monkeypatch.setattr(push_module, "RESTART_DELAY_S", 0.05)
    started: list[HubServers] = []

    async def make(script, *, env: bool = True, config: bool = True, detector=None, cameras=None, signed_in: bool = True) -> Running:
        script_path = tmp_path / "script.json"
        script_path.write_text(json.dumps(script))
        monkeypatch.setenv("FAKE_PUSH_SCRIPT", str(script_path))
        holder: dict[str, Hub] = {}
        cloud = CloudBlink(
            tmp_path / "data" / "blink", poll_s=3600, client_class=local_client_class(fake.root), allow_local=True,
            push_gate=lambda: holder["hub"].push_allowed(),
        )
        hub = Hub(make_settings(tmp_path, push=env), blink=cloud, detector=detector, push_command=[sys.executable, CHILD])
        holder["hub"] = hub
        servers = HubServers(hub)
        await servers.start()
        started.append(servers)
        running = Running(hub=hub, servers=servers, tmp_path=tmp_path)
        running.trust_proxy()
        if cameras:
            hub.config.patch({"system": {"cameras": cameras}}, if_match=None, actor="test")
        if signed_in:
            await sign_in(cloud)
        if config:
            hub.config.patch({"system": {"push_events": True}}, if_match=None, actor="test")
        return running

    yield make
    for servers in started:
        await servers.stop()


def started(tmp_path) -> int:
    marker = tmp_path / "script.json.started"
    return len(marker.read_text()) if marker.exists() else 0


def door_id(running: Running) -> str:
    return next(c.id for c in running.hub.config.doc.system.cameras if c.blink_id.endswith("_doorbell_700001"))


def drain(sub) -> list[dict]:
    out = []
    while not sub.queue.empty():
        out.append(json.loads(sub.queue.get_nowait()))
    return out


@pytest.mark.parametrize("env, config", [(False, False), (True, False), (False, True)])
async def test_push_is_off_unless_both_switches_are_on(make_push_hub, tmp_path, fake, env, config):  # noqa: F811
    running = await make_push_hub([*UP, PRESS], env=env, config=config)
    await asyncio.sleep(0.6)
    push = running.hub.push
    assert push.state == "off" and not push.enabled() and started(tmp_path) == 0
    assert "not set" in push.detail
    assert not any("/clients/" in r["path"] or "notification" in r["path"] for r in fake.requests)
    async with running.web_client() as web:
        body = (await web.get("/api/v1/system")).json()["push"]
    assert body["state"] == "off" and body["switches"] == {"config": config, "env": env}
    assert running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='doorbell'") == 0


async def test_with_both_on_the_token_is_bound_to_blink_once_and_never_stored_in_clear(make_push_hub, tmp_path, fake):  # noqa: F811
    running = await make_push_hub([*UP, {"sleep": 0.2}, {"exit": 1}])
    push = running.hub.push
    await until(lambda: push.state == "connected")
    await until(lambda: started(tmp_path) >= 3)  # the child exits and is started again (twice)
    await asyncio.sleep(0.3)
    calls = await update_calls(fake)
    assert len(calls) == 1 and calls[0]["path"] == f"/clients/{CLIENT}/update"  # once per token, not per start
    assert json.loads(calls[0]["body"])["notification_key"] == "fcm-token-for-tests"
    bound = (tmp_path / "data" / "push" / "bound.json").read_text()
    assert "fcm-token-for-tests" not in bound and set(json.loads(bound)) == {"token_sha", "account_sha"}
    codes = [r["code"] for r in running.hub.db.all("SELECT code FROM events WHERE kind='system'")]
    assert "push_registered" in codes and "push_connected" in codes
    async with running.web_client() as web:
        text = (await web.get("/api/v1/system")).text
    assert "fcm-token-for-tests" not in text and str(CLIENT) not in json.dumps(json.loads(text)["push"])


async def test_a_press_becomes_an_event_a_doorbell_message_and_one_receipt(make_push_hub, tmp_path, fake):  # noqa: F811
    receipt = {"return_receipt": "true", "unique_id": "u-1", "account_id": str(ACCOUNT), "tier": "prsg"}
    running = await make_push_hub([*UP, {"sleep": 1.0}, {**PRESS, "receipt": receipt}])
    hub = running.hub
    web_sub, dev_sub = hub.bus.subscribe("web"), hub.bus.subscribe("device")
    await until(lambda: hub.push.counts["doorbell_press"] == 1)
    cam = door_id(running)
    (row,) = hub.db.all("SELECT * FROM events WHERE kind='doorbell'")
    assert (row["source"], row["camera_id"], row["clip_id"]) == ("push", cam, None)
    assert row["ts"] == pytest.approx(time.time() - 1.5, abs=3)
    for sub in (web_sub, dev_sub):
        got = drain(sub)
        bell = [m for m in got if m["t"] == "doorbell"]
        assert bell == [{"t": "doorbell", "camera": cam, "ts": int(row["ts"]), "event": row["id"]}]
        assert any(m["t"] == "event" and m["kind"] == "doorbell" and m["event"] == row["id"] for m in got)
    await until(lambda: any(r["path"] == "/api/v2/notification" for r in fake.requests))
    (ack,) = [r for r in fake.requests if r["path"] == "/api/v2/notification"]
    assert json.loads(ack["body"]) == {"transaction_id": "u-1", "status": "RECEIVED"} and ack["client_id_header"] == str(CLIENT)
    async with running.web_client() as web:
        events = (await web.get("/api/v1/events", params={"limit": 50})).json()["events"]
        press = next(e for e in events if e["id"] == row["id"])
        assert press["kind"] == "doorbell" and press["source"] == "push" and press["clip"] is None
        push = (await web.get("/api/v1/system")).json()["push"]
    assert push["counts"]["doorbell_press"] == 1 and push["recent"][0]["outcome"] == "announced"
    assert 0 < push["recent"][0]["age_s"] < 10 and push["last_push_age_s"] is not None
    # A press never starts a live view by itself: only a display or a browser that asks does (B33).
    assert hub.live.active() == [] and hub.live.started_total == 0
    assert not any(r["path"].endswith("/liveview") for r in fake.requests)


async def test_a_second_press_within_90_seconds_and_a_redelivery_make_nothing_new(make_push_hub):
    running = await make_push_hub([*UP, {"sleep": 1.0}, PRESS, {**PRESS, "id": "a2", "sent_ago": 0.5}, {**PRESS, "dup": True}])
    hub = running.hub
    await until(lambda: hub.push.counts["deduped"] == 1 and hub.push.counts["redelivered"] == 1)
    assert hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='doorbell'") == 1
    assert hub.push.counts["doorbell_press"] == 1


def motion_cam(running: Running) -> str:
    return next(c.id for c in running.hub.config.doc.system.cameras if c.blink_id.endswith("_600001"))


async def test_motion_is_counted_timed_and_sent_quietly_but_never_announced(make_push_hub):
    running = await make_push_hub([*UP, {"sleep": 1.0}, MOTION, {**MOTION, "id": "m2"}])
    hub = running.hub
    web_sub, dev_sub = hub.bus.subscribe("web"), hub.bus.subscribe("device")
    await until(lambda: hub.push.counts["camera_motion"] == 2)
    cam = motion_cam(running)
    for sub in (web_sub, dev_sub):
        got = drain(sub)
        assert [m for m in got if m["t"] in ("alert", "doorbell") or (m["t"] == "event" and m["kind"] != "system")] == []  # no banner path, no event record
        (msg,) = [m for m in got if m["t"] == "motion"]  # the second push came less than 5 s after the first
        assert set(msg) == {"t", "camera", "ts"} and msg["camera"] == cam and all(len(k) < 24 for k in msg)
        assert msg["ts"] == pytest.approx(time.time() - 1.5, abs=3)
    assert hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind IN ('motion','doorbell')") == 0
    assert set(hub.push.last_motion)
    assert hub.push.counts["motion_sent"] == 1 and hub.push.counts["motion_rate_limited"] == 1
    outcomes = [r["outcome"] for r in hub.push.recent]
    assert outcomes == ["counted (a movement message went out less than 5 s ago)", "counted and sent to the tiles"]
    first = hub.db.all("SELECT code FROM events WHERE code='push_first_motion'")
    assert len(first) == 1  # one journal line, not one per push


async def test_a_motion_push_after_the_gap_is_sent_again_so_the_highlight_restarts(make_push_hub, monkeypatch):
    monkeypatch.setattr(push_module, "MOTION_GAP_S", 0.0)
    running = await make_push_hub([*UP, {"sleep": 1.0}, MOTION, {**MOTION, "id": "m2"}, {**MOTION, "id": "m3"}])
    hub = running.hub
    sub = hub.bus.subscribe("web")
    await until(lambda: hub.push.counts["camera_motion"] == 3)
    assert len([m for m in drain(sub) if m["t"] == "motion"]) == 3 and hub.push.counts["motion_rate_limited"] == 0


async def test_motion_for_a_camera_with_its_movement_highlight_off_is_counted_but_not_sent(make_push_hub):
    running = await make_push_hub([*UP, {"sleep": 1.0}, MOTION])
    hub = running.hub
    cam = motion_cam(running)
    hub.config.patch({"system": {"cameras": [{**c.model_dump(), "highlights": {"motion": {"on": False, "s": 30}}}
                                             for c in hub.config.doc.system.cameras if c.id == cam]}}, if_match=None, actor="test")
    sub = hub.bus.subscribe("web")
    await until(lambda: hub.push.counts["camera_motion"] == 1)
    assert [m for m in drain(sub) if m["t"] == "motion"] == []
    assert hub.push.counts["motion_off"] == 1 and "highlight is off" in hub.push.recent[0]["outcome"]


async def test_a_motion_push_right_after_a_press_at_the_same_camera_adds_nothing(make_push_hub):
    both = {"camera": {"network_id": "45001", "camera_id": "700001"}}
    running = await make_push_hub([*UP, {"sleep": 1.0}, PRESS, {**MOTION, **both, "id": "m9"}])
    hub = running.hub
    sub = hub.bus.subscribe("web")
    await until(lambda: hub.push.counts["camera_motion"] == 1)
    got = drain(sub)
    assert [m["t"] for m in got if m["t"] == "doorbell"] == ["doorbell"]
    assert [m for m in got if m["t"] == "motion"] == []
    assert hub.push.counts["motion_after_press"] == 1


async def test_stale_unknown_and_foreign_pushes_are_rejected_with_a_reason(make_push_hub):
    other = {**PRESS, "event_type": "doorbell_unknown", "kind": None, "id": "o1"}
    script = [
        *UP, {"sleep": 1.0},
        {**PRESS, "id": "s1", "sent_ago": 500},
        {**PRESS, "id": "s2", "camera": {"network_id": "45001", "camera_id": "999"}},
        {**PRESS, "id": "s3", "account_id": "1"},
        {**PRESS, "id": "s4", "camera": {}},
        {**PRESS, "id": "s5", "sent_ago": None},
        {**PRESS, "id": "s6", "reject": "sender_mismatch"},
        other,
    ]
    running = await make_push_hub(script)
    hub = running.hub
    await until(lambda: len(hub.push.recent) >= 7)
    assert dict(hub.push.rejected) == {
        "stale": 1, "device_not_found": 1, "account_mismatch": 1, "missing_device_identity": 1,
        "missing_timestamp": 1, "sender_mismatch": 1,
    }
    assert dict(hub.push.other) == {"media/doorbell_unknown": 1}
    assert hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='doorbell'") == 0


async def test_switching_off_in_the_configuration_stops_the_child(make_push_hub, tmp_path):
    running = await make_push_hub([*UP])
    hub = running.hub
    await until(lambda: hub.push.state == "connected")
    proc = hub.push._proc
    assert proc is not None and proc.poll() is None
    hub.config.patch({"system": {"push_events": False}}, if_match=None, actor="test")
    await until(lambda: hub.push.state == "off", timeout=10)
    await until(lambda: proc.poll() is not None)
    assert not hub.push_allowed()


async def test_a_refused_registration_shows_as_an_error_with_the_reason_and_is_not_retried_in_a_loop(make_push_hub, fake, monkeypatch):  # noqa: F811
    fake.push_update_status = 404
    monkeypatch.setattr(push_module, "BIND_RETRY_S", (600.0,))
    running = await make_push_hub([*UP])
    hub = running.hub
    await until(lambda: hub.push.state == "error")
    assert "Blink answered HTTP 404" in hub.push.detail and hub.push.bound is False
    await asyncio.sleep(0.5)
    assert len(await update_calls(fake)) == 1
    async with running.web_client() as web:
        push = (await web.get("/api/v1/system")).json()["push"]
    assert push["state"] == "error" and "HTTP 404" in push["detail"]
    assert any("Blink push:" in (r["message"] or "") for r in hub.db.all("SELECT message FROM events WHERE code='push_error'"))


async def test_no_usable_client_id_is_reported_clearly(make_push_hub, fake):  # noqa: F811
    fake.client_id_header = "not usable!"
    running = await make_push_hub([*UP], signed_in=False)
    cloud = running.hub.blink
    await sign_in(cloud)
    cloud._client.auth.state.pop("client_id")
    running.hub.config.patch({"system": {"push_events": True}}, if_match=None, actor="test")
    await until(lambda: running.hub.push.state == "error")
    assert running.hub.push.detail.startswith("push: no usable Blink client id (home-screen header: lowercase+other characters")
    assert "not usable" not in running.hub.push.detail
    async with running.web_client() as web:
        shapes = (await web.get("/api/v1/system")).json()["push"]["client_id"]
    assert shapes["header_shape"] is None or "not usable" not in shapes["header_shape"]


async def test_a_dying_push_child_never_stops_clips_being_filed(make_push_hub, card):
    running = await make_push_hub([{"exit": 3}])
    hub = running.hub
    summary = await running.sim(card)
    assert summary.filed == len(card.uploads)
    assert hub.push.state in ("registering", "error", "reconnecting")


# ---- a clip after its press -------------------------------------------------------------------------------------


DOOR = {"id": "doorbell", "name": "Doorbell", "type": "doorbell", "blink_id": "45001_doorbell_700001"}
ANY_MOVEMENT = {"id": "any", "labels": [], "cooldown_s": {"per_camera": 0}}


async def clip_after_a_press(make_running, card, detector, *, rules):
    running = await make_running(detector=detector)
    hub = running.hub
    hub.config.patch({"system": {"cameras": [DOOR], "alerts": {"max_age_s": 10_000_000}}}, if_match=None, actor="test")
    await running.upload(card, "08-00-00_Doorbell_001")
    await hub.pipeline.drain(60)
    clip = hub.db.one("SELECT id, event_id, start_utc FROM clips WHERE camera_id='doorbell'")
    hub.config.patch({"system": {"alert_rules": rules}}, if_match=None, actor="test")
    hub.events.record_push_event(camera_id="doorbell", kind="doorbell", ts=clip["start_utc"] - 30)
    hub.pipeline.enqueue(clip["id"])
    await hub.pipeline.drain(60)
    return hub, clip


async def test_the_clip_that_follows_a_press_does_not_announce_again_when_it_adds_nothing(make_running, card):
    hub, clip = await clip_after_a_press(make_running, card, FakeDetector(script=lambda i: []), rules=[ANY_MOVEMENT])
    (row,) = hub.db.all("SELECT fired, reason FROM alerts WHERE event_id=?", (clip["event_id"],))
    assert (row["fired"], row["reason"]) == (0, "press_dedupe")


async def test_the_clip_that_follows_a_press_still_announces_what_the_detector_found(make_running, card):
    hub, clip = await clip_after_a_press(make_running, card, FakeDetector(), rules=[ANY_MOVEMENT])
    (row,) = hub.db.all("SELECT fired, reason, label FROM alerts WHERE event_id=?", (clip["event_id"],))
    assert (row["fired"], row["reason"], row["label"]) == (1, None, "person")


async def test_a_clip_with_no_press_is_untouched(make_running, card):
    running = await make_running(detector=FakeDetector(script=lambda i: []))
    hub = running.hub
    hub.config.patch({"system": {"cameras": [DOOR], "alerts": {"max_age_s": 10_000_000}, "alert_rules": [ANY_MOVEMENT]}}, if_match=None, actor="test")
    await running.upload(card, "08-00-00_Doorbell_001")
    await hub.pipeline.drain(60)
    (row,) = hub.db.all("SELECT fired, reason FROM alerts")
    assert (row["fired"], row["reason"]) == (1, None)
