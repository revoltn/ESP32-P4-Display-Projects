"""Web Push to people's phones (kents_plan_v02 section 1): keys, subscriptions, preferences, delivery, pictures.

A real push service is never contacted. ``FakePushService`` is an aiohttp server on 127.0.0.1 that answers like
one (201, or what a test asks for) and keeps each request; ``Device`` holds a test subscription's own keys, so a
test can decrypt what the hub sent (RFC 8291, aes128gcm) and check the payload, and check the VAPID signature.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import time
from dataclasses import dataclass, field
from datetime import datetime
from zoneinfo import ZoneInfo

import http_ece
import pytest
import pytest_asyncio
from aiohttp import web
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from py_vapid import Vapid02

from blink_hub import prefs
from blink_hub.prefs import KindPrefs, Prefs, QuietHours
from blink_hub.webpush import (
    PAYLOAD_MAX, PICTURE_TTL_S, SECRET_PICTURE, SECRET_VAPID, Note, WebPush, b64url, build_payload, picture_check, picture_signature,
)

from conftest import Running
from fake_detector import FakeDetector

FAST = {"retry_delays": (0.15, 0.15, 0.15), "poll_s": 0.05}
TZ = ZoneInfo("Australia/Brisbane")


# ---- a fake push service and fake devices -------------------------------------------------------------


@dataclass
class Device:
    """A browser's push subscription, with the private half a real browser keeps to itself."""

    endpoint: str
    key: ec.EllipticCurvePrivateKey
    auth: bytes

    @property
    def p256dh(self) -> str:
        return b64url(self.key.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint))

    def body(self, label: str | None = None) -> dict:
        out = {"endpoint": self.endpoint, "keys": {"p256dh": self.p256dh, "auth": b64url(self.auth)}, "expirationTime": None}
        if label:
            out["label"] = label
        return out

    def decrypt(self, data: bytes) -> dict:
        return json.loads(http_ece.decrypt(data, private_key=self.key, auth_secret=self.auth, version="aes128gcm"))


@dataclass
class FakePushService:
    base: str = ""
    requests: list[dict] = field(default_factory=list)
    statuses: dict[str, list[int]] = field(default_factory=dict)  # path -> statuses answered in turn; then 201

    def device(self, name: str) -> Device:
        return Device(f"{self.base}/push/{name}", ec.generate_private_key(ec.SECP256R1()), os.urandom(16))

    def to(self, device: Device) -> list[dict]:
        return [r for r in self.requests if r["path"] == device.endpoint.removeprefix(self.base)]


@pytest_asyncio.fixture
async def pushsvc():
    svc = FakePushService()

    async def handle(request: web.Request) -> web.Response:
        body = await request.read()
        svc.requests.append({"path": request.path, "headers": dict(request.headers), "body": body})
        queue = svc.statuses.get(request.path) or []
        return web.Response(status=queue.pop(0) if queue else 201)

    app = web.Application()
    app.router.add_route("POST", "/{tail:.*}", handle)
    runner = web.AppRunner(app)
    await runner.setup()
    site = web.TCPSite(runner, "127.0.0.1", 0)
    await site.start()
    svc.base = f"http://127.0.0.1:{runner.addresses[0][1]}"
    yield svc
    await runner.cleanup()


async def hub_with_push(make_running, **kwargs) -> Running:
    running = await make_running(webpush_options=FAST, **kwargs)
    running.trust_proxy()
    running.hub.webpush.http_hosts.add("127.0.0.1")  # the fake service is plain http on loopback
    running.hub.config.patch({"system": {"webpush": {"contact": "https://hub.example.test"}}}, if_match=None, actor="test")
    return running


async def subscribe(running: Running, device: Device, user: str = "kim", role: str = "viewer", label: str | None = None) -> dict:
    async with running.web_client(role=role, user=user, **{"User-Agent": "Mozilla/5.0 (Linux; Android 15) Chrome/140.0 Mobile"}) as c:
        r = await c.post("/api/v1/push/subs", json=device.body(label))
        assert r.status_code == 200, r.text
        return r.json()


async def wait_for(predicate, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        await asyncio.sleep(0.03)
    raise AssertionError("condition not reached in time")


def alert_note(event: str = "evt-1", camera: str = "front", labels: tuple[str, ...] = ("person",), ts: float | None = None) -> Note:
    return Note(kind="alert", title="Person at Front", body="Front at 10:00", ts=ts or time.time(), tag=f"event:{event}",
                url=f"/events/{event}", event=event, camera=camera, labels=labels, snooze=f"camera:{camera}")


# ---- keys -------------------------------------------------------------------------------------------------


async def test_the_vapid_key_pair_is_made_once_kept_in_the_secrets_file_and_reused(make_running, caplog):
    caplog.set_level(logging.DEBUG)
    running = await make_running()
    running.trust_proxy()
    assert running.hub.secrets.get(SECRET_VAPID) is None
    async with running.web_client(role="viewer", user="kim") as c:
        first = (await c.get("/api/v1/push/key")).json()
        again = (await c.get("/api/v1/push/key")).json()
    assert first["key"] == again["key"] and first["enabled"] is True and first["pictures"] is True
    pem = running.hub.secrets.get(SECRET_VAPID)
    assert pem and pem.startswith("-----BEGIN")
    raw = b64url_decode_padded(first["key"])
    assert len(raw) == 65 and raw[0] == 4
    # A new WebPush over the same secrets file (a restart) has the same public key.
    other = WebPush(running.hub.db, running.hub.secrets, lambda: running.hub.config.doc)
    assert other.public_key() == first["key"]
    # The private key never reaches the log, the configuration or the share.
    body = pem.split("-----")[2].strip().splitlines()[0]
    assert body not in caplog.text
    assert body not in running.hub.config.path.read_text(encoding="utf-8")
    assert not any(body in p.read_text(errors="ignore") for p in running.share.rglob("*.json"))


def b64url_decode_padded(text: str) -> bytes:
    import base64

    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


# ---- subscriptions --------------------------------------------------------------------------------------


async def test_subscribe_list_rename_mute_and_remove_only_your_own_devices(make_running, pushsvc):
    running = await hub_with_push(make_running)
    phone = pushsvc.device("kim-phone")
    mine = await subscribe(running, phone, "kim")
    assert mine["user"] == "kim" and mine["mine"] is True and mine["browser"] == "Chrome on Android" and mine["label"] == "Chrome on Android"
    assert mine["service"] == "127.0.0.1" and "endpoint" not in mine
    again = await subscribe(running, phone, "kim")  # the app checks in on every start: an upsert, not a second row
    assert again["id"] == mine["id"]
    other = await subscribe(running, pushsvc.device("sam-phone"), "sam")

    async with running.web_client(role="viewer", user="kim") as kim, running.web_client(role="viewer", user="sam") as sam, \
            running.web_client(role="admin", user="alex") as admin:
        listed = (await kim.get("/api/v1/push/subs")).json()
        assert [d["id"] for d in listed["devices"]] == [mine["id"]] and listed["people"] is None
        # Someone else's device: invisible, and cannot be changed or removed.
        assert (await sam.delete(f"/api/v1/push/subs/{mine['id']}")).status_code == 404
        assert (await sam.patch(f"/api/v1/push/subs/{mine['id']}", json={"muted": True})).status_code == 404
        # Rename and mute my own.
        r = await kim.patch(f"/api/v1/push/subs/{mine['id']}", json={"label": "Kim's phone", "muted": True})
        assert r.status_code == 200 and r.json()["label"] == "Kim's phone" and r.json()["muted"] is True
        assert (await kim.patch(f"/api/v1/push/subs/{mine['id']}", json={"colour": "red"})).status_code == 422
        # The admin sees everyone, per person, and may remove a device but not rename it.
        everyone = (await admin.get("/api/v1/push/subs")).json()
        assert {d["user"] for d in everyone["devices"]} == {"kim", "sam"}
        assert everyone["people"] == [{"user": "kim", "devices": 1}, {"user": "sam", "devices": 1}]
        assert (await admin.patch(f"/api/v1/push/subs/{other['id']}", json={"muted": True})).status_code == 403
        assert (await admin.delete(f"/api/v1/push/subs/{other['id']}")).status_code == 204
        assert (await sam.get("/api/v1/push/subs")).json()["devices"] == []
        assert (await kim.delete(f"/api/v1/push/subs/{mine['id']}")).status_code == 204
        assert (await kim.get("/api/v1/push/subs")).json()["devices"] == []
    events = running.hub.db.all("SELECT message FROM events WHERE code='push_device_removed'")
    assert [e["message"] for e in events] == ["alex removed a notification device of sam"]


async def test_a_browser_that_signs_in_as_someone_else_becomes_their_device(make_running, pushsvc):
    running = await hub_with_push(make_running)
    phone = pushsvc.device("shared")
    first = await subscribe(running, phone, "kim", label="Hall tablet")
    second = await subscribe(running, phone, "sam")
    assert second["id"] == first["id"] and second["user"] == "sam" and second["label"] == "Chrome on Android"
    assert len(running.hub.webpush.subs()) == 1


async def test_replacing_a_subscription_after_pushsubscriptionchange(make_running, pushsvc):
    running = await hub_with_push(make_running)
    old, new = pushsvc.device("old"), pushsvc.device("new")
    await subscribe(running, old, "kim")
    async with running.web_client(role="viewer", user="kim") as c:
        r = await c.post("/api/v1/push/subs", json={**new.body(), "replaces": old.endpoint})
        assert r.status_code == 200
    assert [s["endpoint"] for s in running.hub.webpush.subs()] == [new.endpoint]


@pytest.mark.parametrize(
    "endpoint, why",
    [
        ("https://evil.example.test/push/1", "not a known browser push service"),
        ("http://fcm.googleapis.com/fcm/send/abc", "must be an https address"),
        ("https://user:pw@fcm.googleapis.com/fcm/send/abc", "must be an https address"),
        ("https://fcm.googleapis.com.evil.test/x", "not a known browser push service"),
        ("http://10.0.0.5:8080/admin", "must be an https address"),
    ],
)
async def test_subscriptions_only_point_at_browser_push_services(make_running, pushsvc, endpoint, why):
    running = await hub_with_push(make_running)
    good = pushsvc.device("x").body()
    async with running.web_client(role="viewer", user="kim") as c:
        r = await c.post("/api/v1/push/subs", json={**good, "endpoint": endpoint})
    assert r.status_code == 422 and why in r.json()["detail"]
    assert running.hub.webpush.subs() == []


async def test_subscription_keys_are_checked(make_running, pushsvc):
    running = await hub_with_push(make_running)
    body = pushsvc.device("x").body()
    async with running.web_client(role="viewer", user="kim") as c:
        bad_point = {**body, "keys": {**body["keys"], "p256dh": "A" * 87}}
        assert (await c.post("/api/v1/push/subs", json=bad_point)).status_code == 422
        bad_auth = {**body, "keys": {**body["keys"], "auth": "A" * 30}}
        assert (await c.post("/api/v1/push/subs", json=bad_auth)).status_code == 422
        # A real FCM address is accepted (it is only stored here; nothing is sent in this test).
        real = {**body, "endpoint": "https://fcm.googleapis.com/fcm/send/abc:def"}
        assert (await c.post("/api/v1/push/subs", json=real)).status_code == 200


async def test_every_push_route_needs_a_signed_in_user(make_running):
    running = await make_running()
    running.trust_proxy()
    async with running.web_client(role=None, user=None) as anon:
        for method, path in (("get", "/api/v1/push/key"), ("get", "/api/v1/push/subs"), ("post", "/api/v1/push/test"),
                             ("get", "/api/v1/me/prefs"), ("get", "/api/v1/push/log")):
            assert (await getattr(anon, method)(path)).status_code == 401, path


# ---- preferences ----------------------------------------------------------------------------------------


async def test_preferences_default_save_and_validate(make_running):
    running = await make_running()
    running.trust_proxy()
    async with running.web_client(role="viewer", user="kim") as c, running.web_client(role="viewer", user="sam") as sam:
        got = (await c.get("/api/v1/me/prefs")).json()
        assert got == Prefs().model_dump()
        assert got["kinds"] == {"doorbell": True, "person": True, "vehicle": False, "animal": False, "motion": False, "health": False}
        mine = {**got, "kinds": {**got["kinds"], "vehicle": True}, "cameras": ["front", "front", "drive"],
                "quiet": {"on": True, "start": "22:30", "end": "06:00", "doorbell": False}}
        r = await c.put("/api/v1/me/prefs", json=mine)
        assert r.status_code == 200 and r.json()["cameras"] == ["front", "drive"] and r.json()["kinds"]["vehicle"] is True
        assert (await c.get("/api/v1/me/prefs")).json()["quiet"]["start"] == "22:30"
        assert (await sam.get("/api/v1/me/prefs")).json() == Prefs().model_dump()  # per person
        for bad in (
            {**got, "cameras": ["Front Door"]},
            {**got, "cameras": "some"},
            {**got, "quiet": {**got["quiet"], "start": "25:00"}},
            {**got, "kinds": {**got["kinds"], "aliens": True}},
            {**got, "extra": 1},
            {**got, "cameras": [f"c{i}" for i in range(65)]},
        ):
            assert (await c.put("/api/v1/me/prefs", json=bad)).status_code == 422, bad


def _at(hhmm: str) -> float:
    return datetime(2026, 11, 26, int(hhmm[:2]), int(hhmm[3:]), tzinfo=TZ).timestamp()


QUIET = QuietHours(on=True, start="22:00", end="07:00", doorbell=True)
QUIET_STRICT = QuietHours(on=True, start="22:00", end="07:00", doorbell=False)


@pytest.mark.parametrize(
    "case, p, kind, labels, camera, at, expect",
    [
        ("default: a doorbell press", Prefs(), "doorbell", (), "front", "12:00", (True, "")),
        ("default: a person", Prefs(), "alert", ("person",), "front", "12:00", (True, "")),
        ("default: a vehicle only", Prefs(), "alert", ("vehicle",), "front", "12:00", (False, "kind")),
        ("default: movement with nothing seen", Prefs(), "alert", (), "front", "12:00", (False, "kind")),
        ("default: health", Prefs(), "health", (), None, "12:00", (False, "kind")),
        ("vehicles on", Prefs(kinds=KindPrefs(vehicle=True)), "alert", ("vehicle",), "front", "12:00", (True, "")),
        ("person and vehicle, vehicles on, person off", Prefs(kinds=KindPrefs(person=False, vehicle=True)), "alert", ("person", "vehicle"), "front", "12:00", (True, "")),
        ("animal off", Prefs(), "alert", ("animal",), "front", "12:00", (False, "kind")),
        ("any movement on: nothing seen", Prefs(kinds=KindPrefs(motion=True)), "alert", (), "front", "12:00", (True, "")),
        ("any movement on: an animal", Prefs(kinds=KindPrefs(motion=True)), "alert", ("animal",), "front", "12:00", (True, "")),
        ("health on", Prefs(kinds=KindPrefs(health=True)), "health", (), None, "12:00", (True, "")),
        ("doorbell off", Prefs(kinds=KindPrefs(doorbell=False)), "doorbell", (), "front", "12:00", (False, "kind")),
        ("master off", Prefs(on=False), "doorbell", (), "front", "12:00", (False, "off")),
        ("master off: a test still goes", Prefs(on=False), "test", (), None, "12:00", (True, "")),
        ("one camera: that one", Prefs(cameras=["front"]), "alert", ("person",), "front", "12:00", (True, "")),
        ("one camera: another", Prefs(cameras=["front"]), "alert", ("person",), "drive", "12:00", (False, "camera")),
        ("one camera: health has no camera", Prefs(cameras=["front"], kinds=KindPrefs(health=True)), "health", (), None, "12:00", (True, "")),
        ("no cameras at all", Prefs(cameras=[]), "doorbell", (), "front", "12:00", (False, "camera")),
        ("quiet: a person at 23:30", Prefs(quiet=QUIET), "alert", ("person",), "front", "23:30", (False, "quiet")),
        ("quiet: a person at 06:59", Prefs(quiet=QUIET), "alert", ("person",), "front", "06:59", (False, "quiet")),
        ("quiet: a person at 07:00", Prefs(quiet=QUIET), "alert", ("person",), "front", "07:00", (True, "")),
        ("quiet: a person at 21:59", Prefs(quiet=QUIET), "alert", ("person",), "front", "21:59", (True, "")),
        ("quiet: the doorbell rings through", Prefs(quiet=QUIET), "doorbell", (), "front", "02:00", (True, "")),
        ("quiet: the doorbell too", Prefs(quiet=QUIET_STRICT), "doorbell", (), "front", "02:00", (False, "quiet")),
        ("quiet: health at night", Prefs(quiet=QUIET, kinds=KindPrefs(health=True)), "health", (), None, "03:00", (False, "quiet")),
        ("quiet in the day window", Prefs(quiet=QuietHours(on=True, start="09:00", end="17:00")), "alert", ("person",), "front", "12:00", (False, "quiet")),
        ("quiet all day (equal times)", Prefs(quiet=QuietHours(on=True, start="08:00", end="08:00")), "alert", ("person",), "front", "20:00", (False, "quiet")),
        ("quiet switched off", Prefs(quiet=QuietHours(on=False)), "alert", ("person",), "front", "23:30", (True, "")),
    ],
)
def test_who_gets_what(case, p, kind, labels, camera, at, expect):
    assert prefs.wants(p, kind=kind, labels=labels, camera=camera, ts=_at(at), tz=TZ) == expect, case


# ---- the payload ----------------------------------------------------------------------------------------


def test_the_payload_has_the_fields_and_stays_under_3_kb():
    note = alert_note()
    doc = json.loads(build_payload(note, "/api/v1/push/pic/evt-1?e=1&s=x", 7))
    assert doc == {"v": 1, "kind": "alert", "title": "Person at Front", "body": "Front at 10:00", "tag": "event:evt-1",
                   "url": "/events/evt-1", "ts": int(note.ts), "event": "evt-1", "camera": "front",
                   "image": "/api/v1/push/pic/evt-1?e=1&s=x", "snooze": "camera:front", "id": 7}
    huge = Note(kind="alert", title="Ä" * 2000, body="ü" * 5000, ts=1.0, tag="t", url="/events/x", event="x")
    data = build_payload(huge, None, 1)
    assert len(data) <= PAYLOAD_MAX
    out = json.loads(data)
    assert out["title"].endswith("…") and len(out["title"]) <= 96 and out["body"].endswith("…")


# ---- delivery ---------------------------------------------------------------------------------------------


async def test_a_message_is_encrypted_for_the_device_signed_by_the_hub_with_ttl_and_urgency(make_running, pushsvc):
    running = await hub_with_push(make_running)
    phone = pushsvc.device("kim")
    await subscribe(running, phone, "kim")
    wp = running.hub.webpush
    cases = [
        (Note(kind="doorbell", title="Doorbell", body="b", ts=time.time(), tag="event:d1", url="/events/d1", event="d1", camera="front"), "60", "high"),
        (alert_note("a1"), "600", "normal"),
    ]
    running.hub.db.execute("INSERT INTO user_prefs (user, data_json, updated_at) VALUES ('kim', ?, 0)",
                           (json.dumps(Prefs(kinds=KindPrefs(health=True)).model_dump()),))
    cases.append((Note(kind="health", title="Display offline", body="b", ts=time.time(), tag="health:display", url="/system"), "3600", "low"))
    for note, ttl, urgency in cases:
        before = len(pushsvc.requests)
        assert len(wp.announce(note)) == 1
        await wait_for(lambda: len(pushsvc.requests) == before + 1)
        req = pushsvc.requests[-1]
        h = {k.lower(): v for k, v in req["headers"].items()}
        assert h["ttl"] == ttl and h["urgency"] == urgency and h["content-encoding"] == "aes128gcm"
        assert len(h["topic"]) <= 32 and h["topic"].replace("-", "").replace("_", "").isalnum()
        assert Vapid02.verify(h["authorization"])  # signed with the hub's key, and the key is the one /push/key gives
        assert h["authorization"].split("k=")[1] == wp.public_key()
        claims = json.loads(b64url_decode_padded(h["authorization"].split("t=")[1].split(",")[0].split(".")[1]))
        assert claims["aud"] == pushsvc.base and claims["sub"] == "https://hub.example.test" and claims["exp"] > time.time()
        doc = phone.decrypt(req["body"])
        assert doc["kind"] == note.kind and doc["title"] == note.title and doc["tag"] == note.tag and doc["url"] == note.url
    await running.hub.notifier.drain(10)
    states = [json.loads(r["deliveries"])[0]["state"] for r in running.hub.db.all("SELECT deliveries FROM push_sends ORDER BY id")]
    assert states == ["sent", "sent", "sent"]
    assert running.hub.webpush.sub(1)["last_ok_at"] is not None


async def test_the_same_tag_has_the_same_topic_and_one_event_is_told_once(make_running, pushsvc):
    running = await hub_with_push(make_running)
    await subscribe(running, pushsvc.device("kim"), "kim")
    wp = running.hub.webpush
    press = Note(kind="doorbell", title="Doorbell", body="b", ts=time.time(), tag="event:p1", url="/events/p1", event="p1", camera="front")
    assert len(wp.announce(press)) == 1
    assert wp.announce(alert_note("p1")) == []  # the alert for the same press: already told
    await running.hub.notifier.drain(10)
    assert len(pushsvc.requests) == 1


async def test_410_and_404_delete_the_subscription(make_running, pushsvc):
    running = await hub_with_push(make_running)
    gone, lost, fine = pushsvc.device("gone"), pushsvc.device("lost"), pushsvc.device("fine")
    for d in (gone, lost, fine):
        await subscribe(running, d, "kim")
    pushsvc.statuses["/push/gone"] = [410]
    pushsvc.statuses["/push/lost"] = [404]
    running.hub.webpush.announce(alert_note())
    await running.hub.notifier.drain(10)
    assert [s["endpoint"] for s in running.hub.webpush.subs()] == [fine.endpoint]
    (row,) = running.hub.db.all("SELECT deliveries, next_retry_at FROM push_sends")
    states = sorted(d["state"] for d in json.loads(row["deliveries"]))
    assert states == ["gone", "gone", "sent"] and row["next_retry_at"] is None


async def test_failures_are_retried_then_the_device_rests(make_running, pushsvc):
    running = await hub_with_push(make_running)
    flaky = pushsvc.device("flaky")
    await subscribe(running, flaky, "kim")
    pushsvc.statuses["/push/flaky"] = [500, 503]
    running.hub.webpush.announce(alert_note("r1"))
    await wait_for(lambda: len(pushsvc.to(flaky)) == 3, 10)
    await running.hub.notifier.drain(10)
    (row,) = running.hub.db.all("SELECT deliveries FROM push_sends")
    (d,) = json.loads(row["deliveries"])
    assert d["state"] == "sent" and d["attempts"] == 3
    assert running.hub.webpush.sub(1)["fails"] == 0  # a success resets the count

    # Three failures in a row: the device rests, new messages skip it, and nothing is sent past the lifetime.
    pushsvc.statuses["/push/flaky"] = [500, 500, 500, 500]
    running.hub.webpush.announce(alert_note("r2"))
    await wait_for(lambda: len(pushsvc.to(flaky)) == 6, 10)
    await asyncio.sleep(0.4)
    sub = running.hub.webpush.sub(1)
    assert sub["fails"] == 3 and sub["rest_until"] > time.time() + 200
    running.hub.webpush.announce(alert_note("r3"))
    await running.hub.notifier.drain(10)
    last = json.loads(running.hub.db.all("SELECT deliveries FROM push_sends ORDER BY id DESC LIMIT 1")[0]["deliveries"])[0]
    assert last["state"] == "skipped" and "resting" in last["error"]
    assert len(pushsvc.to(flaky)) == 6


async def test_a_retry_never_goes_past_the_lifetime(make_running, pushsvc):
    running = await hub_with_push(make_running)
    running.hub.config.patch({"system": {"webpush": {"ttl_s": {"doorbell": 0}}}}, if_match=None, actor="test")
    d = pushsvc.device("x")
    await subscribe(running, d, "kim")
    pushsvc.statuses["/push/x"] = [500]
    running.hub.webpush.announce(Note(kind="doorbell", title="D", body="b", ts=time.time(), tag="event:z", url="/events/z", event="z"))
    await running.hub.notifier.drain(10)
    (row,) = running.hub.db.all("SELECT deliveries, next_retry_at FROM push_sends")
    assert json.loads(row["deliveries"])[0]["state"] == "gave_up" and row["next_retry_at"] is None


async def test_a_refused_message_is_not_retried(make_running, pushsvc):
    running = await hub_with_push(make_running)
    d = pushsvc.device("x")
    await subscribe(running, d, "kim")
    pushsvc.statuses["/push/x"] = [413]
    running.hub.webpush.announce(alert_note())
    await running.hub.notifier.drain(10)
    assert json.loads(running.hub.db.all("SELECT deliveries FROM push_sends")[0]["deliveries"])[0]["state"] == "failed"
    assert len(pushsvc.requests) == 1


async def test_muted_devices_and_preferences_decide_who_is_sent_what(make_running, pushsvc):
    running = await hub_with_push(make_running)
    kim_phone, kim_tablet, sam_phone, ann_phone = (pushsvc.device(n) for n in ("kim-p", "kim-t", "sam-p", "ann-p"))
    await subscribe(running, kim_phone, "kim")
    tablet = await subscribe(running, kim_tablet, "kim")
    await subscribe(running, sam_phone, "sam")
    await subscribe(running, ann_phone, "ann")
    async with running.web_client(role="viewer", user="kim") as kim, running.web_client(role="viewer", user="sam") as sam, \
            running.web_client(role="viewer", user="ann") as ann:
        await kim.patch(f"/api/v1/push/subs/{tablet['id']}", json={"muted": True})
        base = (await sam.get("/api/v1/me/prefs")).json()
        await sam.put("/api/v1/me/prefs", json={**base, "cameras": ["drive"]})
        await ann.put("/api/v1/me/prefs", json={**base, "on": False})
    running.hub.webpush.announce(alert_note("m1", camera="front"))
    await running.hub.notifier.drain(10)
    assert [r["path"] for r in pushsvc.requests] == ["/push/kim-p"]


async def test_the_flood_guard_holds_back_and_says_so_once(make_running, pushsvc):
    running = await hub_with_push(make_running)
    running.hub.config.patch({"system": {"webpush": {"max_per_user_hour": 2}}}, if_match=None, actor="test")
    phone = pushsvc.device("kim")
    await subscribe(running, phone, "kim")
    for i in range(5):
        running.hub.webpush.announce(alert_note(f"f{i}"))
    await running.hub.notifier.drain(10)
    rows = running.hub.db.all("SELECT kind, reason FROM push_sends ORDER BY id")
    assert [(r["kind"], r["reason"]) for r in rows] == [
        ("alert", None), ("alert", None), ("alert", "flood_cap"), ("notice", None), ("alert", "flood_cap"), ("alert", "flood_cap"),
    ]
    kinds = [phone.decrypt(r["body"])["kind"] for r in pushsvc.requests]
    assert kinds == ["alert", "alert", "notice"]


async def test_a_test_goes_to_all_my_devices_even_muted_and_reports(make_running, pushsvc):
    running = await hub_with_push(make_running)
    a, b = pushsvc.device("a"), pushsvc.device("b")
    first = await subscribe(running, a, "kim")
    await subscribe(running, b, "kim")
    await subscribe(running, pushsvc.device("sam"), "sam")
    pushsvc.statuses["/push/b"] = [410]
    async with running.web_client(role="viewer", user="kim") as kim, running.web_client(role="viewer", user="ann") as ann:
        await kim.patch(f"/api/v1/push/subs/{first['id']}", json={"muted": True})
        r = await kim.post("/api/v1/push/test")
        assert r.json() == {"devices": 2, "sent": 1, "failed": 0, "gone": 1}
        assert (await ann.post("/api/v1/push/test")).status_code == 409
        log = (await kim.get("/api/v1/push/log")).json()["sends"]
        assert log[0]["kind"] == "test" and log[0]["title"] == "Test notification" and log[0]["user"] == "kim"
    await running.hub.notifier.drain(10)
    await asyncio.sleep(0.3)  # a few turns of the retry clock: the test was sent once, not again by the queue
    (only,) = pushsvc.to(a)
    assert a.decrypt(only["body"])["url"] == "/notifications"
    assert pushsvc.to(pushsvc.device("sam")) == []


async def test_switched_off_in_the_config_sends_nothing(make_running, pushsvc):
    running = await hub_with_push(make_running)
    running.hub.config.patch({"system": {"webpush": {"enabled": False}}}, if_match=None, actor="test")
    await subscribe(running, pushsvc.device("kim"), "kim")
    assert running.hub.webpush.announce(alert_note()) == []


async def test_a_press_is_not_sent_while_its_camera_is_snoozed(make_running, pushsvc):
    running = await hub_with_push(make_running)
    await subscribe(running, pushsvc.device("kim"), "kim")
    running.hub.alerts.snooze("camera:front", time.time() + 3600, "kim")
    assert running.hub.webpush.press("front", "Front", "p9", time.time()) == []
    assert len(running.hub.webpush.press("drive", "Drive", "p10", time.time())) == 1
    await running.hub.notifier.drain(10)
    assert len(pushsvc.requests) == 1


async def test_a_doorbell_press_from_blink_push_reaches_the_phone_at_once(make_running, pushsvc):
    running = await hub_with_push(make_running)
    running.hub.config.patch({"system": {"cameras": [{"id": "door", "name": "Front door", "type": "doorbell"}]}}, if_match=None, actor="test")
    phone = pushsvc.device("kim")
    await subscribe(running, phone, "kim")
    sent = time.time() - 1.0
    running.hub.push._press("door", sent, 1.0, {"category": "doorbell", "event_type": "press"})  # what push.py does for a press
    await running.hub.notifier.drain(10)
    (req,) = pushsvc.requests
    doc = phone.decrypt(req["body"])
    event = running.hub.db.scalar("SELECT id FROM events WHERE kind='doorbell'")
    assert doc["kind"] == "doorbell" and doc["title"] == "Doorbell: someone is at Front door" and doc["event"] == event
    assert doc["url"] == f"/events/{event}" and doc["snooze"] == "camera:door" and "image" not in doc  # a press has no thumbnail yet
    assert {k.lower(): v for k, v in req["headers"].items()}["urgency"] == "high"


async def test_open_sends_are_given_up_or_made_due_at_start(make_running, pushsvc):
    running = await hub_with_push(make_running)
    wp = running.hub.webpush
    now = time.time()
    for created, ttl in ((now - 4000, 3600), (now - 30, 600)):
        running.hub.db.execute(
            "INSERT INTO push_sends (user, kind, created_at, ttl, urgency, topic, payload, deliveries, next_retry_at) "
            "VALUES ('kim', 'alert', ?, ?, 'normal', 't', '{}', ?, ?)",
            (created, ttl, json.dumps([{"target": "device:1", "sub": 1, "state": "retry", "attempts": 1}]), now + 999),
        )
    assert wp.recover(now) == 1
    rows = running.hub.db.all("SELECT deliveries, next_retry_at FROM push_sends ORDER BY id")
    assert json.loads(rows[0]["deliveries"])[0]["state"] == "gave_up" and rows[0]["next_retry_at"] is None
    assert rows[1]["next_retry_at"] == now


# ---- the signed picture link ------------------------------------------------------------------------------


def test_picture_links_expire_and_cannot_be_forged():
    key, other = b"k" * 32, b"o" * 32
    now = 1_800_000_000.0
    exp = int(now + PICTURE_TTL_S)
    sig = picture_signature(key, "evt-1", exp)
    assert picture_check(key, "evt-1", exp, sig, now) is None
    assert picture_check(key, "evt-1", str(exp), sig, now + PICTURE_TTL_S) is None
    assert picture_check(key, "evt-1", exp, sig, now + PICTURE_TTL_S + 1) == "link_expired"
    assert picture_check(key, "evt-2", exp, sig, now) == "bad_link"  # another event
    assert picture_check(key, "evt-1", exp + 1, sig, now) == "bad_link"  # a longer life
    assert picture_check(other, "evt-1", exp, sig, now) == "bad_link"  # another hub's key
    assert picture_check(key, "evt-1", exp, sig[:-1] + ("A" if sig[-1] != "A" else "B"), now) == "bad_link"
    assert picture_check(key, "evt-1", "soon", sig, now) == "bad_link"
    assert picture_check(key, "evt-1", exp, "", now) == "bad_link"
    far = int(now + 86400)
    assert picture_check(key, "evt-1", far, picture_signature(key, "evt-1", far), now) == "bad_link"  # never minted that long


async def test_an_alert_reaches_the_phone_with_a_picture_link_that_works_without_a_session(make_running, card, pushsvc):
    running = await hub_with_push(make_running, detector=FakeDetector())
    running.hub.config.patch({"system": {
        "alerts": {"max_age_s": 10_000_000},
        "alert_rules": [{"id": "people", "labels": ["person"], "cooldown_s": {"per_camera": 0}, "external": False, "title": "{what} at {camera}"}],
    }}, if_match=None, actor="test")
    phone, deaf = pushsvc.device("kim"), pushsvc.device("sam")
    await subscribe(running, phone, "kim")
    await subscribe(running, deaf, "sam")
    async with running.web_client(role="viewer", user="sam") as sam:
        base = (await sam.get("/api/v1/me/prefs")).json()
        await sam.put("/api/v1/me/prefs", json={**base, "kinds": {**base["kinds"], "person": False}})
    _, outcome = await running.upload(card, "08-00-00_Doorbell_001")
    await running.hub.pipeline.drain(60)
    event = outcome.answer.body["event"]
    await running.hub.notifier.drain(15)
    (req,) = pushsvc.to(phone)
    assert pushsvc.to(deaf) == []
    doc = phone.decrypt(req["body"])
    assert doc["kind"] == "alert" and doc["event"] == event and doc["title"] == "Person at Doorbell" and doc["url"] == f"/events/{event}"
    assert doc["snooze"] == f"camera:{doc['camera']}" and doc["tag"] == f"event:{event}"
    link = doc["image"]
    assert link.startswith(f"/api/v1/push/pic/{event}?e=")

    # The link works with no identity at all (the phone may fetch it without the session) ...
    async with running.web_client(role=None, user=None) as anon:
        r = await anon.get(link)
        assert r.status_code == 200 and r.headers["content-type"] == "image/webp" and r.content[:4] == b"RIFF"
        # ... and opens nothing else: the thumbnail route, other events, a changed link.
        assert (await anon.get(f"/api/v1/events/{event}/thumb")).status_code == 401
        assert (await anon.get(f"/api/v1/events/{event}")).status_code == 401
        assert (await anon.get(link.replace(event, "other-event"))).status_code == 403
        assert (await anon.get(link.replace("&s=", "&s=x"))).status_code == 403
        assert (await anon.get(f"/api/v1/push/pic/{event}")).status_code == 422
        assert (await anon.get("/api/v1/push/pic/../events")).status_code in (401, 403, 404, 422)
    # Only through the trusted proxy.
    async with running.web_client(role=None, user=None, peer="203.0.113.9") as stranger:
        assert (await stranger.get(link)).status_code == 401
    # An expired link.
    key = running.hub.webpush.picture_key()
    old = int(time.time() - 5)
    async with running.web_client(role=None, user=None) as anon:
        r = await anon.get(f"/api/v1/push/pic/{event}?e={old}&s={picture_signature(key, event, old)}")
        assert r.status_code == 410
    # Switched off: no link in new messages, and old links stop working.
    running.hub.config.patch({"system": {"webpush": {"pictures": False}}}, if_match=None, actor="test")
    async with running.web_client(role=None, user=None) as anon:
        assert (await anon.get(link)).status_code == 404
    assert running.hub.secrets.get(SECRET_PICTURE)


async def test_nothing_secret_reaches_the_log(make_running, pushsvc, caplog):
    caplog.set_level(logging.DEBUG)
    running = await hub_with_push(make_running)
    phone = pushsvc.device("token-ABCDEFGHIJKLMNOP")
    await subscribe(running, phone, "kim")
    pushsvc.statuses[phone.endpoint.removeprefix(pushsvc.base)] = [500]
    running.hub.webpush.announce(alert_note())
    await running.hub.notifier.drain(10)
    async with running.web_client(role="viewer", user="kim") as kim:
        await kim.post("/api/v1/push/test")
    # Everything the hub and its libraries logged; the fake push service's own access log is the test's, not the hub's.
    text = "\n".join(r.getMessage() for r in caplog.records if r.name != "aiohttp.access")
    assert "webpush:" in text  # it does log, by device id and host
    for secret in ("token-ABCDEFGHIJKLMNOP", phone.p256dh, b64url(phone.auth), running.hub.secrets.get(SECRET_VAPID).splitlines()[1]):
        assert secret not in text


# ---- the health watch and the doorbell picture reach the phones (the merge of the three steps) ----------------------


async def set_prefs(running: Running, user: str, **change) -> None:
    async with running.web_client(role="viewer", user=user) as c:
        base = (await c.get("/api/v1/me/prefs")).json()
        for key, value in change.items():
            base[key] = {**base[key], **value} if isinstance(value, dict) else value
        assert (await c.put("/api/v1/me/prefs", json=base)).status_code == 200


async def test_a_health_alert_reaches_the_phones_of_the_people_who_chose_health(make_running, pushsvc):
    running = await hub_with_push(make_running, detector=FakeDetector())
    hub = running.hub
    kim, sam, lee = pushsvc.device("kim"), pushsvc.device("sam"), pushsvc.device("lee")
    for device, user in ((kim, "kim"), (sam, "sam"), (lee, "lee")):
        await subscribe(running, device, user)
    await set_prefs(running, "kim", kinds={"health": True})
    await set_prefs(running, "lee", kinds={"health": True}, quiet={"on": True, "start": "00:00", "end": "00:00"})  # all day
    # sam keeps the default: no health notices

    def detector_notes(device) -> list[dict]:
        return [d for d in (device.decrypt(r["body"]) for r in pushsvc.to(device)) if d["tag"] == "health:detector"]

    hub.detector = hub.detection.detector = FakeDetector(unavailable="bad_model")
    assert ("detector", "warn", "ok") in hub.health.evaluate()
    await hub.notifier.drain(10)
    (problem,) = detector_notes(kim)
    assert problem["kind"] == "health" and problem["url"] == "/system" and "update" not in problem
    assert detector_notes(sam) == [] and detector_notes(lee) == []

    hub.detector = hub.detection.detector = FakeDetector()
    assert ("detector", "ok", "warn") in hub.health.evaluate()
    await hub.notifier.drain(10)
    first, recovered = detector_notes(kim)
    assert recovered["tag"] == first["tag"] and recovered["body"].startswith("Recovered")  # replaces the problem on the phone

    # Snoozed (all): the health alert is held back, so nothing reaches the phone either.
    hub.alerts.snooze("all", time.time() + 600, "kim")
    hub.detector = hub.detection.detector = FakeDetector(unavailable="bad_model")
    assert ("detector", "warn", "ok") in hub.health.evaluate()
    await hub.notifier.drain(10)
    assert len(detector_notes(kim)) == 2


async def test_the_picture_update_replaces_the_press_quietly_for_those_who_got_it(make_running, pushsvc):
    running = await hub_with_push(make_running)
    hub = running.hub
    kim, sam = pushsvc.device("kim"), pushsvc.device("sam")
    await subscribe(running, kim, "kim")
    await subscribe(running, sam, "sam")
    await set_prefs(running, "sam", kinds={"doorbell": False})
    event_id = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    assert len(hub.webpush.press("door", "Front door", event_id, time.time())) == 1
    await hub.notifier.drain(10)
    # The picture arrives (doorbell_shot.py writes the press's thumbnail, then calls press_picture).
    src = hub.settings.share_dir / "pic.jpg"
    from PIL import Image

    Image.new("RGB", (640, 360), (40, 90, 160)).save(src, "JPEG")
    assert hub.media.write_thumb(event_id, src)
    assert len(hub.webpush.press_picture(event_id)) == 1
    await hub.notifier.drain(10)
    press, update = (kim.decrypt(r["body"]) for r in pushsvc.to(kim))
    assert press["tag"] == update["tag"] == f"event:{event_id}" and update["title"] == press["title"]
    assert "image" not in press and "update" not in press
    assert update["update"] is True and update["image"].startswith(f"/api/v1/push/pic/{event_id}?e=")
    topics = [{k.lower(): v for k, v in r["headers"].items()}["topic"] for r in pushsvc.to(kim)]
    assert topics[0] == topics[1]
    assert pushsvc.to(sam) == []
    # Only people who were told about the press; nobody when nobody was.
    other = hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    assert hub.webpush.press_picture(other) == []
