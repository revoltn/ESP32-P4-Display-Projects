"""Web Push to people's phones: the hub's built-in delivery kind beside Apprise (kents_plan_v02 section 1).

Apprise targets are addressed to a secret (a Telegram bot, a Slack hook). This kind is addressed to PEOPLE: each
signed-in user switches notifications on for their own devices (the browser hands the web app a push
subscription, which the app gives to the hub) and chooses what they get (prefs.py). Nothing here needs an
account with anyone: the hub signs each message with its own VAPID key pair and encrypts it for the device
(RFC 8291, done by ``pywebpush``); the browser maker's push service only carries the ciphertext.

- **Keys:** one VAPID key pair, made on first use and kept in the private secrets file (``webpush_vapid_key``,
  PEM). Never logged, never in the configuration or the repository. Deleting the secret makes a new pair, and
  every device must then switch notifications on again.
- **Who gets what:** ``announce`` asks each subscribed person's preferences (kind, cameras, quiet hours) and makes
  one ``push_sends`` row per person, with one delivery per device (muted devices are left out). A person who was
  already told about the same event in the last 10 minutes is not told again (a press and the alert for it).
- **Payload:** JSON under 3 KB: title, body, kind, event id, camera, time, a tag (repeats replace each other on the
  phone; the same value, hashed, is the push service's ``Topic``), the page to open and, optionally, a signed
  link to the event's thumbnail. Urgency and lifetime per kind: doorbell high / 60 s, alert normal / 600 s,
  health low / 3600 s (``system.webpush.ttl_s``).
- **Delivery:** the same retry clock and delivery words as the Apprise targets (notify.py): +30 s, +2 min,
  +10 min, then given up; never past the message's lifetime. A 404 or 410 from the push service means the
  device unsubscribed: the subscription is deleted. Other failures count ``fails`` on the subscription; from the
  third in a row it rests (5 min, doubling, at most 6 h) and new messages skip it until a send works again.
- **Flood guard:** at most ``system.webpush.max_per_user_hour`` per person per hour; above it messages are held
  (recorded with the reason ``flood_cap``) and one notice says so.
- **Privacy:** endpoints are capability URLs: they are never logged in full (only the push service's host and the
  subscription id) and never returned by the API.
- **Picture:** the thumbnail is behind the sign-in proxy, and the phone may fetch it without the session. With
  ``system.webpush.pictures`` on, the payload carries ``/api/v1/push/pic/<event>?e=<expiry>&s=<signature>``:
  HMAC-SHA256 with a hub secret (``webpush_picture_key``), one event, the 320 px thumbnail only, valid for 10
  minutes, no listing. That path alone is let through ``ProxyAuth`` without an identity (still only from the
  trusted proxy); it works without a session only if the proxy also lets that path through.
"""

from __future__ import annotations

import asyncio
import base64
import hashlib
import hmac
import json
import logging
import re
import secrets as pysecrets
import time
from dataclasses import dataclass, field
from typing import Any, Callable, Iterable, Sequence
from urllib.parse import quote, urlsplit

from . import API_PREFIX, prefs, tzrule
from .config import SecretsStore
from .config_models import ConfigDoc
from .db import Database, dumps, loads
from .notify import POLL_S, RETRY_DELAYS_S, STALE_AFTER_S

log = logging.getLogger(__name__)

SECRET_VAPID = "webpush_vapid_key"
SECRET_PICTURE = "webpush_picture_key"
PAYLOAD_MAX = 3000
TITLE_MAX = 96
BODY_MAX = 240
PICTURE_TTL_S = 600
SEND_TIMEOUT_S = 15.0
DEDUPE_S = 600.0
REST_AFTER_FAILS = 3
REST_FIRST_S = 300.0
REST_MAX_S = 6 * 3600.0
KEEP_SENDS_S = 30 * 86400.0
URGENCY = {"doorbell": "high", "alert": "normal", "health": "low", "test": "normal", "notice": "normal"}
# Push services a browser hands out subscriptions for. A subscription elsewhere is refused, so a signed-in user
# cannot make the hub post to an address of their choosing.
PUSH_HOSTS = ("fcm.googleapis.com", "android.googleapis.com", "push.services.mozilla.com", "notify.windows.com", "push.apple.com")

SCHEMA = """
-- One row per device that switched notifications on (webpush.py). The endpoint is a capability URL: never logged, never returned.
CREATE TABLE IF NOT EXISTS push_subs (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    user        TEXT NOT NULL,
    endpoint    TEXT NOT NULL UNIQUE,
    p256dh      TEXT NOT NULL,
    auth        TEXT NOT NULL,
    ua          TEXT,
    label       TEXT,
    created_at  REAL NOT NULL,
    seen_at     REAL,
    last_ok_at  REAL,
    fails       INTEGER NOT NULL DEFAULT 0,
    rest_until  REAL,
    muted       INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS push_subs_user ON push_subs (user);

-- One row per (notification, person): what was sent, held back or retried, with one delivery per device.
CREATE TABLE IF NOT EXISTS push_sends (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    user          TEXT NOT NULL,
    kind          TEXT NOT NULL,
    event_id      TEXT,
    camera_id     TEXT,
    created_at    REAL NOT NULL,
    ttl           INTEGER NOT NULL,
    urgency       TEXT NOT NULL,
    topic         TEXT NOT NULL,
    payload       TEXT NOT NULL,
    reason        TEXT,
    deliveries    TEXT NOT NULL DEFAULT '[]',
    next_retry_at REAL
);
CREATE INDEX IF NOT EXISTS push_sends_user ON push_sends (user, created_at);
CREATE INDEX IF NOT EXISTS push_sends_event ON push_sends (event_id);
"""


def b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("ascii")


def b64url_decode(text: str) -> bytes:
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def endpoint_host(endpoint: str) -> str:
    return (urlsplit(endpoint).hostname or "?").lower()


def browser_label(ua: str | None) -> str:
    """A short name for a device from its User-Agent: "Chrome on Android"."""
    ua = ua or ""
    browser = next((name for pat, name in (("EdgA?/", "Edge"), ("SamsungBrowser", "Samsung Internet"), ("Firefox/", "Firefox"),
                                           ("Chrome/", "Chrome"), ("Safari/", "Safari")) if re.search(pat, ua)), "Browser")
    system = next((name for pat, name in (("Android", "Android"), ("iPhone|iPad", "iOS"), ("Windows", "Windows"),
                                          ("Mac OS X|Macintosh", "Mac"), ("CrOS", "ChromeOS"), ("Linux", "Linux")) if re.search(pat, ua)), "")
    return f"{browser} on {system}" if system else browser


# ---- signed picture links --------------------------------------------------------------------------


def picture_signature(key: bytes, event_id: str, expires: int) -> str:
    return b64url(hmac.new(key, f"pic1|{event_id}|{expires}".encode("utf-8"), hashlib.sha256).digest())


def picture_check(key: bytes, event_id: str, expires: str | int | None, signature: str | None, now: float) -> str | None:
    """None when the link is good; else why not: ``bad_link`` or ``link_expired``."""
    try:
        exp = int(str(expires))
    except (TypeError, ValueError):
        return "bad_link"
    if not signature or not hmac.compare_digest(picture_signature(key, event_id, exp), signature):
        return "bad_link"
    if exp < now:
        return "link_expired"
    if exp > now + PICTURE_TTL_S + 60:  # we never mint a longer one
        return "bad_link"
    return None


# ---- what to send -------------------------------------------------------------------------------------


@dataclass
class Note:
    """One thing to tell people about. ``kind``: doorbell, alert, health, test or notice."""

    kind: str
    title: str
    body: str
    ts: float
    tag: str
    url: str
    event: str | None = None
    camera: str | None = None
    labels: Sequence[str] = field(default_factory=tuple)
    picture: bool = False
    snooze: str | None = None  # the scope "Snooze 1 hour" uses; None = no snooze action
    update: bool = False  # replaces an earlier notification with the same tag quietly (a press's picture)


def clip(text: str, limit: int) -> str:
    return text if len(text) <= limit else text[: limit - 1].rstrip() + "…"


def build_payload(note: Note, image: str | None, send_id: int | None = None) -> bytes:
    """The JSON the service worker gets, under PAYLOAD_MAX bytes (the body, then the title, are shortened)."""
    title, body = clip(note.title, TITLE_MAX), clip(note.body, BODY_MAX)
    while True:
        doc: dict[str, Any] = {"v": 1, "kind": note.kind, "title": title, "body": body, "tag": note.tag, "url": note.url, "ts": int(note.ts)}
        for key, value in (("event", note.event), ("camera", note.camera), ("image", image), ("snooze", note.snooze), ("id", send_id)):
            if value is not None:
                doc[key] = value
        if note.update:
            doc["update"] = True
        data = json.dumps(doc, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        if len(data) <= PAYLOAD_MAX:
            return data
        if len(body) > 20:
            body = clip(body, max(20, len(body) // 2))
        elif len(title) > 20:
            title = clip(title, max(20, len(title) // 2))
        else:  # an absurd tag or url: drop the extras
            image = None
            note = Note(note.kind, title, body, note.ts, note.tag[:64], note.url[:200], update=note.update)


def topic_for(tag: str) -> str:
    """The push service's Topic header: at most 32 URL-safe characters; a newer message with the same topic replaces one not yet delivered."""
    return b64url(hashlib.sha256(tag.encode("utf-8")).digest())[:32]


class EndpointRefused(ValueError):
    pass


class WebPush:
    def __init__(
        self, db: Database, secrets: SecretsStore, config_doc: Callable[[], ConfigDoc], media: Any = None, alerts: Any = None,
        *, retry_delays: tuple[float, ...] = RETRY_DELAYS_S, poll_s: float = POLL_S,
    ) -> None:
        self.db, self.secrets, self._doc, self.media, self.alerts = db, secrets, config_doc, media, alerts
        self.retry_delays = retry_delays
        self.poll_s = poll_s
        self.push_hosts: tuple[str, ...] = PUSH_HOSTS
        self.http_hosts: set[str] = set()  # tests only: plain-http push services on these hosts (a fake on 127.0.0.1)
        self._vapid: Any = None
        self._queue: asyncio.Queue[int] = asyncio.Queue()
        self._queued: set[int] = set()
        self._idle = asyncio.Event()
        self._idle.set()
        self._session: Any = None
        self._pruned_at = 0.0
        self._inflight: dict[int, asyncio.Future] = {}  # one try of a send at a time (the worker, POST /push/test)

    # ---- set-up ----------------------------------------------------------------------------------

    def open(self) -> None:
        """Create the tables (additive) once the database is open."""
        for statement in SCHEMA.split(";"):
            if statement.strip():
                self.db.execute(statement)
        prefs.ensure_schema(self.db)

    def vapid(self) -> Any:
        """The hub's VAPID key pair, made and stored on first use."""
        if self._vapid is None:
            from py_vapid import Vapid02

            pem = self.secrets.get(SECRET_VAPID)
            if pem:
                vv = Vapid02.from_pem(pem.encode("ascii"))
            else:
                vv = Vapid02()
                vv.generate_keys()
                self.secrets.set(SECRET_VAPID, vv.private_pem().decode("ascii"))
                log.info("webpush: made a new VAPID key pair (kept in the private secrets file)")
            self._vapid = vv
        return self._vapid

    def public_key(self) -> str:
        """The applicationServerKey the browser subscribes with: the uncompressed P-256 point, base64url."""
        from cryptography.hazmat.primitives import serialization

        raw = self.vapid().public_key.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
        return b64url(raw)

    def picture_key(self) -> bytes:
        text = self.secrets.get(SECRET_PICTURE)
        if not text:
            text = b64url(pysecrets.token_bytes(32))
            self.secrets.set(SECRET_PICTURE, text)
        return b64url_decode(text)

    def picture_url(self, event_id: str, now: float | None = None) -> str:
        expires = int((time.time() if now is None else now) + PICTURE_TTL_S)
        sig = picture_signature(self.picture_key(), event_id, expires)
        return f"{API_PREFIX}/push/pic/{quote(event_id, safe='')}?e={expires}&s={sig}"

    # ---- subscriptions ---------------------------------------------------------------------------

    def check_endpoint(self, endpoint: str) -> None:
        parts = urlsplit(endpoint)
        host = (parts.hostname or "").lower()
        if parts.scheme == "http" and host in self.http_hosts:
            return
        if parts.scheme != "https" or not host or parts.username or parts.password:
            raise EndpointRefused("the endpoint must be an https address of a browser push service")
        if not any(host == h or host.endswith("." + h) for h in self.push_hosts):
            raise EndpointRefused("the endpoint is not a known browser push service")

    @staticmethod
    def check_keys(p256dh: str, auth: str) -> None:
        try:
            point, secret = b64url_decode(p256dh), b64url_decode(auth)
        except (ValueError, TypeError):
            raise EndpointRefused("the subscription keys are not base64url") from None
        if len(point) != 65 or point[0] != 4 or len(secret) != 16:
            raise EndpointRefused("the subscription keys have the wrong size")

    def subscribe(
        self, user: str, endpoint: str, p256dh: str, auth: str, *, ua: str | None, label: str | None = None,
        replaces: str | None = None, now: float | None = None,
    ) -> dict[str, Any]:
        """Add or refresh this device's subscription for ``user``. Raises EndpointRefused."""
        self.check_endpoint(endpoint)
        self.check_keys(p256dh, auth)
        now = time.time() if now is None else now
        if replaces and replaces != endpoint:
            self.db.execute("DELETE FROM push_subs WHERE endpoint=? AND user=?", (replaces, user))
        ua = (ua or "")[:300] or None
        with self.db.transaction() as conn:
            old = conn.execute("SELECT id, user, label FROM push_subs WHERE endpoint=?", (endpoint,)).fetchone()
            if old is None:
                conn.execute(
                    "INSERT INTO push_subs (user, endpoint, p256dh, auth, ua, label, created_at, seen_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                    (user, endpoint, p256dh, auth, ua, label or browser_label(ua), now, now),
                )
            elif old["user"] != user:  # the browser is now signed in as someone else: it is their device now
                conn.execute(
                    "UPDATE push_subs SET user=?, p256dh=?, auth=?, ua=?, label=?, created_at=?, seen_at=?, last_ok_at=NULL, fails=0, "
                    "rest_until=NULL, muted=0 WHERE id=?",
                    (user, p256dh, auth, ua, label or browser_label(ua), now, now, old["id"]),
                )
            else:
                conn.execute(
                    "UPDATE push_subs SET p256dh=?, auth=?, ua=?, label=COALESCE(?, label), seen_at=? WHERE id=?",
                    (p256dh, auth, ua, label, now, old["id"]),
                )
        row = self.db.one("SELECT * FROM push_subs WHERE endpoint=?", (endpoint,))
        assert row is not None
        log.info("webpush: %s switched notifications on for device %d (%s)", user, row["id"], endpoint_host(endpoint))
        return self.sub_json(row, user)

    def sub(self, sub_id: int):
        return self.db.one("SELECT * FROM push_subs WHERE id=?", (sub_id,))

    def subs(self, user: str | None = None) -> list[Any]:
        if user is None:
            return self.db.all("SELECT * FROM push_subs ORDER BY user, id")
        return self.db.all("SELECT * FROM push_subs WHERE user=? ORDER BY id", (user,))

    def update_sub(self, sub_id: int, *, label: str | None = None, muted: bool | None = None) -> None:
        if label is not None:
            self.db.execute("UPDATE push_subs SET label=? WHERE id=?", (label, sub_id))
        if muted is not None:
            self.db.execute("UPDATE push_subs SET muted=? WHERE id=?", (1 if muted else 0, sub_id))

    def delete_sub(self, sub_id: int) -> bool:
        return self.db.execute("DELETE FROM push_subs WHERE id=?", (sub_id,)).rowcount > 0

    @staticmethod
    def sub_json(row, me: str | None = None) -> dict[str, Any]:
        return {
            "id": row["id"], "user": row["user"], "label": row["label"] or browser_label(row["ua"]), "browser": browser_label(row["ua"]),
            "service": endpoint_host(row["endpoint"]), "created": row["created_at"], "seen": row["seen_at"], "last_ok": row["last_ok_at"],
            "fails": row["fails"], "muted": bool(row["muted"]), "mine": me is not None and row["user"] == me,
        }

    # ---- what happened -> notes ------------------------------------------------------------------

    def alert_fired(self, facts: Any, fired: Sequence[tuple[Any, Any, str]]) -> list[int]:
        """An alert rule fired (alerts.AlertService.apply): tell the people who want it. ``fired``: (rule, match, title)."""
        if not fired:
            return []
        labels: list[str] = []
        for _, match, _ in fired:
            labels.extend(k for k in match.labels if k not in labels)
        local = _local_clock(facts.ts, facts.tz)
        doorbell = facts.kind == "doorbell"
        note = Note(
            kind="doorbell" if doorbell else "alert", title=fired[0][2], body=f"{facts.camera_name} at {local}",
            ts=facts.ts, tag=f"event:{facts.event_id}", url=f"/events/{quote(facts.event_id, safe='')}",
            event=facts.event_id, camera=facts.camera_id, labels=tuple(labels), picture=True, snooze=f"camera:{facts.camera_id}",
        )
        return self.announce(note)

    def press(self, camera_id: str, camera_name: str, event_id: str, ts: float) -> list[int]:
        """A doorbell press heard through Blink's push channel (push.py), announced at once."""
        if self._snoozed(camera_id):
            log.info("webpush: the press at %s is not sent: alerts for it are snoozed", camera_id)
            return []
        doc = self._doc()
        note = Note(
            kind="doorbell", title=f"Doorbell: someone is at {camera_name}", body=f"Pressed at {_local_clock(ts, tzrule.get_zone(doc.system.timezone))}",
            ts=ts, tag=f"event:{event_id}", url=f"/events/{quote(event_id, safe='')}", event=event_id, camera=camera_id,
            picture=True, snooze=f"camera:{camera_id}",
        )
        return self.announce(note)

    def press_picture(self, event_id: str) -> list[int]:
        """A doorbell press's picture is ready (doorbell_shot.py): the people who were told about the press get it again
        with the same tag, so the phone replaces the press's notification by one with the picture, without ringing again.
        Only them, once (the press gets one picture), past the per-event de-duplication and the hourly cap."""
        rows = self.db.all(
            "SELECT user, camera_id, payload FROM push_sends WHERE event_id=? AND kind='doorbell' AND reason IS NULL ORDER BY id",
            (event_id,),
        )
        if not rows:
            return []
        try:
            first = json.loads(rows[0]["payload"] or "{}")
        except ValueError:
            first = {}
        camera_id = rows[0]["camera_id"]
        note = Note(
            kind="doorbell", title=str(first.get("title") or "Doorbell"), body=str(first.get("body") or ""),
            ts=float(first.get("ts") or time.time()), tag=f"event:{event_id}", url=f"/events/{quote(event_id, safe='')}",
            event=event_id, camera=camera_id, picture=True, snooze=f"camera:{camera_id}" if camera_id else None, update=True,
        )
        return self.announce(note, users=list(dict.fromkeys(r["user"] for r in rows)))

    def health(self, code: str, title: str, body: str, ts: float | None = None) -> list[int]:
        """A health alert (the health watch, after the merge): to the people who chose ``health``."""
        note = Note(kind="health", title=title, body=body, ts=time.time() if ts is None else ts, tag=f"health:{code}", url="/system")
        return self.announce(note)

    def _snoozed(self, camera_id: str) -> bool:
        if self.alerts is None:
            return False
        try:
            active = self.alerts.active_snoozes(time.time())
        except Exception:  # snoozes are advice here; a press is never lost to a failed lookup
            return False
        return "all" in active or f"camera:{camera_id}" in active

    # ---- making the sends ------------------------------------------------------------------------

    def announce(self, note: Note, *, users: Iterable[str] | None = None, now: float | None = None, queue: bool = True) -> list[int]:
        """One ``push_sends`` row per person who wants ``note``; queued at once unless the caller delivers them itself
        (``queue=False``: POST /push/test, which reports the outcome). Returns the row ids."""
        doc = self._doc()
        cfg = doc.system.webpush
        if not cfg.enabled and note.kind != "test":
            return []
        now = time.time() if now is None else now
        tz = tzrule.get_zone(doc.system.timezone)
        only = set(users) if users is not None else None
        by_user: dict[str, list[Any]] = {}
        for row in self.subs():
            if only is not None and row["user"] not in only:
                continue
            if row["muted"] and note.kind != "test":
                continue
            by_user.setdefault(row["user"], []).append(row)
        image = None
        if note.picture and note.event and cfg.pictures and self.media is not None:
            try:
                if self.media.thumb_path(note.event).is_file():
                    image = self.picture_url(note.event, now)
            except Exception:
                log.exception("webpush: no picture link for %s", note.event)
        ttl = {"doorbell": cfg.ttl_s.doorbell, "alert": cfg.ttl_s.alert, "health": cfg.ttl_s.health}.get(note.kind, cfg.ttl_s.alert)
        urgency = URGENCY.get(note.kind, "normal")
        ids: list[int] = []
        for user, devices in by_user.items():
            ok, why = prefs.wants(prefs.load(self.db, user), kind=note.kind, labels=note.labels, camera=note.camera, ts=note.ts, tz=tz)
            if not ok:
                continue
            if note.event and not note.update and note.kind not in ("test", "notice") and self.db.scalar(
                "SELECT 1 FROM push_sends WHERE user=? AND event_id=? AND created_at > ?", (user, note.event, now - DEDUPE_S)
            ):
                continue  # already told about this event (a press, then the alert for it)
            held = None
            if note.kind not in ("test", "notice") and not note.update and self.sent_last_hour(user, now) >= cfg.max_per_user_hour:
                held = "flood_cap"
            deliveries = [] if held else [
                {"target": f"device:{d['id']}", "sub": d["id"], "state": "pending", "attempts": 0, "error": None, "at": None} for d in devices
            ]
            cur = self.db.execute(
                "INSERT INTO push_sends (user, kind, event_id, camera_id, created_at, ttl, urgency, topic, payload, reason, deliveries, "
                "next_retry_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, '', ?, ?, ?)",
                (user, note.kind, note.event, note.camera, now, ttl, urgency, topic_for(note.tag), held, dumps(deliveries), None if held else now),
            )
            send_id = int(cur.lastrowid)
            self.db.execute("UPDATE push_sends SET payload=? WHERE id=?", (build_payload(note, image, send_id).decode("utf-8"), send_id))
            if held:
                log.info("webpush: %s has had %d notifications this hour; send %d held back", user, cfg.max_per_user_hour, send_id)
                self._flood_notice(user, now, cfg.max_per_user_hour)
                continue
            ids.append(send_id)
        if queue:
            for send_id in ids:
                self.enqueue(send_id)
        return ids

    def sent_last_hour(self, user: str, now: float) -> int:
        return int(self.db.scalar(
            "SELECT COUNT(*) FROM push_sends WHERE user=? AND created_at > ? AND reason IS NULL AND kind NOT IN ('test', 'notice')",
            (user, now - 3600),
        ) or 0)

    def _flood_notice(self, user: str, now: float, cap: int) -> None:
        key = f"webpush_flood_notice:{user}"
        if now - float(self.db.get_meta(key, "0") or 0) < 3600:
            return
        self.db.set_meta(key, str(now))
        self.announce(
            Note(kind="notice", title="Notifications are held back", body=f"More than {cap} in the last hour. The rest are in the app.",
                 ts=now, tag="notice:flood", url="/events"),
            users=[user], now=now,
        )

    # ---- the queue and the retry clock (the same words and delays as notify.py) ----------------------

    def enqueue(self, send_id: int) -> None:
        if send_id not in self._queued:
            self._queued.add(send_id)
            self._idle.clear()
            self._queue.put_nowait(send_id)

    async def drain(self, timeout: float | None = None) -> None:
        await asyncio.wait_for(self._idle.wait(), timeout)

    def recover(self, now: float | None = None) -> int:
        """At start: give up open sends older than notify.STALE_AFTER_S or past their lifetime; make the rest due."""
        now = time.time() if now is None else now
        due = 0
        for row in self.db.all("SELECT id, created_at, ttl, deliveries FROM push_sends WHERE next_retry_at IS NOT NULL"):
            if now - row["created_at"] > min(STALE_AFTER_S, max(row["ttl"], 1)):
                deliveries = loads(row["deliveries"], [])
                for d in deliveries:
                    if d.get("state") in ("pending", "retry"):
                        d.update(state="gave_up", error="hub restarted", at=int(now))
                self.db.execute("UPDATE push_sends SET deliveries=?, next_retry_at=NULL WHERE id=?", (dumps(deliveries), row["id"]))
            else:
                self.db.execute("UPDATE push_sends SET next_retry_at=? WHERE id=?", (now, row["id"]))
                due += 1
        return due

    async def run_forever(self) -> None:
        worker = asyncio.create_task(self._worker(), name="webpush-sender")
        try:
            while True:
                now = time.time()
                for row in self.db.all("SELECT id FROM push_sends WHERE next_retry_at IS NOT NULL AND next_retry_at <= ?", (now,)):
                    self.enqueue(row["id"])
                if now - self._pruned_at > 3600:
                    self._pruned_at = now
                    self.db.execute("DELETE FROM push_sends WHERE created_at < ?", (now - KEEP_SENDS_S,))
                await asyncio.sleep(self.poll_s)
        finally:
            worker.cancel()
            await asyncio.gather(worker, return_exceptions=True)
            await self.close()

    async def close(self) -> None:
        session, self._session = self._session, None
        if session is not None:
            await session.close()

    async def _worker(self) -> None:
        while True:
            send_id = await self._queue.get()
            try:
                await self.deliver(send_id)
            except asyncio.CancelledError:
                raise
            except Exception:
                log.exception("webpush: send %d failed", send_id)
            finally:
                self._queued.discard(send_id)
                if self._queue.empty():
                    self._idle.set()

    async def deliver(self, send_id: int) -> dict[str, int]:
        """Try every open delivery of one send now (or wait for the try already running). Returns counts by state."""
        running = self._inflight.get(send_id)
        if running is not None:
            await asyncio.shield(running)
        else:
            task = asyncio.ensure_future(self._deliver_now(send_id))
            self._inflight[send_id] = task
            try:
                await task
            finally:
                self._inflight.pop(send_id, None)
        row = self.db.one("SELECT deliveries FROM push_sends WHERE id=?", (send_id,))
        counts: dict[str, int] = {}
        for d in loads(row["deliveries"], []) if row is not None else []:
            counts[d["state"]] = counts.get(d["state"], 0) + 1
        return counts

    async def _deliver_now(self, send_id: int) -> None:
        row = self.db.one("SELECT * FROM push_sends WHERE id=?", (send_id,))
        if row is None:
            return
        deliveries = loads(row["deliveries"], [])
        open_ = [d for d in deliveries if d.get("state") in ("pending", "retry")]
        if open_:
            data = row["payload"].encode("utf-8")
            await asyncio.gather(*(self._deliver_one(row, d, data) for d in open_))
        retry = [d["due"] for d in deliveries if d.get("state") == "retry" and d.get("due")]
        self.db.execute("UPDATE push_sends SET deliveries=?, next_retry_at=? WHERE id=?", (dumps(deliveries), min(retry) if retry else None, send_id))

    async def _deliver_one(self, row, d: dict[str, Any], data: bytes) -> None:
        now = time.time()
        d["at"] = int(now)
        sub = self.sub(int(d["sub"]))
        if sub is None:
            d.update(state="gone", error="device removed")
            return
        if sub["user"] != row["user"]:
            d.update(state="skipped", error="device now belongs to someone else")
            return
        if sub["rest_until"] and sub["rest_until"] > now:
            d.update(state="skipped", error="device resting after failures")
            return
        status, error = await self._post(sub, data, ttl=row["ttl"], urgency=row["urgency"], topic=row["topic"])
        d["attempts"] = int(d.get("attempts", 0)) + 1
        where = f"device {sub['id']} ({endpoint_host(sub['endpoint'])})"
        if 200 <= status < 300:
            d.update(state="sent", error=None)
            self.db.execute("UPDATE push_subs SET last_ok_at=?, fails=0, rest_until=NULL WHERE id=?", (now, sub["id"]))
        elif status in (404, 410):
            d.update(state="gone", error=f"http {status}: the device unsubscribed")
            self.delete_sub(sub["id"])
            log.info("webpush: %s of %s is gone (%d); subscription deleted", where, row["user"], status)
            return
        else:
            fails = int(sub["fails"]) + 1
            rest = now + min(REST_MAX_S, REST_FIRST_S * 2 ** (fails - REST_AFTER_FAILS)) if fails >= REST_AFTER_FAILS else None
            self.db.execute("UPDATE push_subs SET fails=?, rest_until=? WHERE id=?", (fails, rest, sub["id"]))
            due = now + self.retry_delays[d["attempts"] - 1] if d["attempts"] <= len(self.retry_delays) else None
            if status in (400, 401, 403, 413):
                d.update(state="failed", error=error)  # the same message would be refused again
            elif due is None or due > row["created_at"] + row["ttl"]:
                d.update(state="gave_up", error=error)
            else:
                d.update(state="retry", error=error, due=due)
        log.info("webpush: send %d (%s) to %s of %s: %s%s", row["id"], row["kind"], where, row["user"], d["state"], f" ({d['error']})" if d.get("error") else "")

    async def _post(self, sub, data: bytes, *, ttl: int, urgency: str, topic: str) -> tuple[int, str]:
        """One encrypted POST to the device's push service. (HTTP status or 0, short error without the address.)"""
        import aiohttp
        from pywebpush import WebPusher

        endpoint = sub["endpoint"]
        parts = urlsplit(endpoint)
        claims = {"sub": self._doc().system.webpush.contact, "aud": f"{parts.scheme}://{parts.netloc}", "exp": int(time.time()) + 12 * 3600}
        try:
            headers = dict(self.vapid().sign(claims))
        except Exception as exc:  # a contact the push library will not sign with
            return 0, f"vapid: {type(exc).__name__}"
        headers.update({"Urgency": urgency, "Topic": topic})
        if self._session is None:
            self._session = aiohttp.ClientSession()
        info = {"endpoint": endpoint, "keys": {"p256dh": sub["p256dh"], "auth": sub["auth"]}}
        try:
            resp = await asyncio.wait_for(
                WebPusher(info, aiohttp_session=self._session).send_async(
                    data, headers, ttl=ttl, timeout=aiohttp.ClientTimeout(total=SEND_TIMEOUT_S)
                ),
                SEND_TIMEOUT_S + 5,
            )
        except asyncio.TimeoutError:
            return 0, "timeout"
        except aiohttp.ClientError as exc:
            return 0, type(exc).__name__
        except Exception as exc:  # the encryption library refused the keys
            return 0, f"{type(exc).__name__}"
        status = int(getattr(resp, "status", 0))
        return status, "" if 200 <= status < 300 else f"http {status}"

    # ---- reading ------------------------------------------------------------------------------------

    def recent(self, user: str | None, limit: int = 20) -> list[dict[str, Any]]:
        sql = "SELECT * FROM push_sends" + (" WHERE user=?" if user else "") + " ORDER BY id DESC LIMIT ?"
        rows = self.db.all(sql, (user, limit) if user else (limit,))
        out = []
        for r in rows:
            payload = loads(r["payload"], {})
            out.append({
                "id": r["id"], "user": r["user"], "kind": r["kind"], "event": r["event_id"], "camera": r["camera_id"],
                "created": r["created_at"], "title": payload.get("title", ""), "reason": r["reason"],
                "deliveries": [{k: d.get(k) for k in ("target", "state", "attempts", "error", "at")} for d in loads(r["deliveries"], [])],
            })
        return out


def _local_clock(ts: float, tz: Any) -> str:
    from datetime import datetime

    return datetime.fromtimestamp(ts, tz=tz).strftime("%H:%M")
