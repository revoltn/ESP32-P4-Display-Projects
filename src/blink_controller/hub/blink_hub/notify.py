"""Sending alerts to outside services with Apprise (N1 design 1.4, FR-ALERT-01, -07, -08, -11).

- One Apprise instance per target, built at send time from the target's secret in the private
  secrets file; the address never appears in the configuration, a log line or an error.
- Sends go through one task, one at a time, each with a 30 s limit, so the error text Apprise
  reports belongs to exactly one target. The text is scrubbed of the secret before it is stored.
- A failed send is retried at +30 s, +2 min and +10 min, then given up. The retry clock is the alert
  row's ``next_retry_at``, read by a loop every 15 s, so a restart loses nothing; deliveries still
  open after 30 minutes are given up at start-up (an old alert is worse than none).
- Apprise's persistent storage lives under the data folder (the image runs without a home).

The Apprise API used (apprise 2.2.0): ``Apprise(asset=AppriseAsset(storage_path=..., storage_mode=...))``,
``add(url)`` (False for an address no plugin understands), ``notify(title=, body=, attach=, timeout=)``
returning an ``AppriseResult`` (truthy only on SUCCESS) whose ``logs()`` yield ``NotifyLogEntry`` items
with ``level`` and ``message``.
"""

from __future__ import annotations

import asyncio
import logging
import re
import time
from pathlib import Path
from typing import Any, Awaitable, Callable

from .config import SecretsStore
from .config_models import ConfigDoc
from .db import Database, dumps, loads

log = logging.getLogger(__name__)

# Apprise and the HTTP library under it write the whole address (token included) to their debug logs.
# The hub reads what it needs from Apprise's result object instead, so neither logger reaches the hub's
# log and neither speaks below WARNING, whatever BLINK_HUB_LOG_LEVEL is.
for _name in ("apprise", "urllib3"):
    logging.getLogger(_name).propagate = False
    logging.getLogger(_name).setLevel(logging.WARNING)

SEND_TIMEOUT_S = 30.0
APPRISE_TIMEOUT_S = 25.0
RETRY_DELAYS_S = (30.0, 120.0, 600.0)  # after the 1st, 2nd and 3rd failed attempt; a 4th failure gives up
POLL_S = 15.0
STALE_AFTER_S = 1800.0  # open deliveries older than this are dropped at start-up
ERROR_LIMIT = 200

Compose = Callable[[Any], Awaitable[tuple[str, str, Path | None]]]


def scrub(text: str, secret: str | None) -> str:
    """Remove a secret, and the pieces of it that look like tokens, from ``text``."""
    if secret:
        text = text.replace(secret, "***")
        for token in re.split(r"[/:@?&=#,;\s]+", secret):
            if len(token) >= 6:
                text = text.replace(token, "***")
    return text.strip()[:ERROR_LIMIT]


def apprise_send(url: str, title: str, body: str, attach: Path | None, storage_dir: Path) -> tuple[bool, str]:
    """Blocking. One notification to one address. Returns (sent, error text; not yet scrubbed)."""
    import apprise

    storage_dir.mkdir(parents=True, exist_ok=True)
    asset = apprise.AppriseAsset(storage_path=str(storage_dir), storage_mode=apprise.PersistentStoreMode.AUTO)
    sender = apprise.Apprise(asset=asset)
    if not sender.add(url):
        return False, "invalid_address"
    result = sender.notify(title=title, body=body, attach=[str(attach)] if attach else None, timeout=APPRISE_TIMEOUT_S)
    if result:
        return True, ""
    notes = [e.message for e in result.logs() if e.level in ("WARNING", "ERROR")]
    return False, "; ".join(notes) or f"send failed ({result.status.name.lower()})"


class Notifier:
    def __init__(
        self,
        db: Database,
        secrets: SecretsStore,
        config_doc: Callable[[], ConfigDoc],
        compose: Compose,
        apprise_dir: Path,
        *,
        send: Callable[..., tuple[bool, str]] = apprise_send,
        retry_delays: tuple[float, ...] = RETRY_DELAYS_S,
        poll_s: float = POLL_S,
        send_timeout_s: float = SEND_TIMEOUT_S,
    ) -> None:
        self.db, self.secrets, self._doc, self._compose, self.apprise_dir = db, secrets, config_doc, compose, apprise_dir
        self._send = send
        self.retry_delays = retry_delays
        self.poll_s = poll_s
        self.send_timeout_s = send_timeout_s
        self._queue: asyncio.Queue[int] = asyncio.Queue()
        self._queued: set[int] = set()
        self._idle = asyncio.Event()
        self._idle.set()
        self._lock = asyncio.Lock()  # one send at a time, test sends and notices included
        # A delivery with kind "picture" is a doorbell press's picture follow-up (doorbell_shot.py), composed by this.
        self.compose_picture: Callable[[Any], Awaitable[tuple[str, str, Path | None] | None]] | None = None
        # The built-in kind beside Apprise, addressed to people instead of a secret: Web Push to the devices each
        # person switched on (webpush.WebPush, set by the hub). Its sends keep their own records (push_sends) with
        # the same delivery words and retry delays as above, and run on this sender's clock (recover, run_forever).
        self.people: Any = None

    # ---- one send -------------------------------------------------------------------------------

    async def send_text(self, target_name: str, title: str, body: str, attach: Path | None = None) -> tuple[bool, str | None]:
        """Send now, through the one-at-a-time lock. Returns (sent, scrubbed error)."""
        target = next((t for t in self._doc().system.alert_targets if t.name == target_name), None)
        if target is None:
            return False, "unknown_target"
        secret = self.secrets.get(target.secret)
        if not secret:
            return False, "secret_missing"
        async with self._lock:
            try:
                ok, error = await asyncio.wait_for(
                    asyncio.to_thread(self._send, secret, title, body, attach, self.apprise_dir), self.send_timeout_s
                )
            except asyncio.TimeoutError:
                return False, "timeout"
            except Exception as exc:  # a plugin that raises instead of returning False
                return False, scrub(f"{type(exc).__name__}: {exc}", secret)
        return ok, None if ok else scrub(error, secret)

    # ---- the queue ------------------------------------------------------------------------------

    def enqueue(self, alert_id: int) -> None:
        if alert_id not in self._queued:
            self._queued.add(alert_id)
            self._idle.clear()
            self._queue.put_nowait(alert_id)

    async def drain(self, timeout: float | None = None) -> None:
        """Wait until every queued delivery has been tried (tests)."""
        await asyncio.wait_for(self._idle.wait(), timeout)
        if self.people is not None:
            await self.people.drain(timeout)

    def recover(self, now: float | None = None) -> int:
        """At start: give up open deliveries of old alerts, make the rest due at once. Returns the number made due."""
        now = time.time() if now is None else now
        due = 0
        for row in self.db.all("SELECT id, created_at, deliveries FROM alerts WHERE next_retry_at IS NOT NULL"):
            deliveries = loads(row["deliveries"], [])
            if now - row["created_at"] > STALE_AFTER_S:
                for d in deliveries:
                    if d.get("state") in ("pending", "retry"):
                        d.update(state="gave_up", error="hub restarted", at=int(now))
                self.db.execute("UPDATE alerts SET deliveries=?, next_retry_at=NULL WHERE id=?", (dumps(deliveries), row["id"]))
            else:
                self.db.execute("UPDATE alerts SET next_retry_at=? WHERE id=?", (now, row["id"]))
                due += 1
        if self.people is not None:
            due += self.people.recover(now)
        return due

    async def run_forever(self) -> None:
        worker = asyncio.create_task(self._worker(), name="notify-sender")
        people = asyncio.create_task(self.people.run_forever(), name="notify-people") if self.people is not None else None
        try:
            while True:
                for row in self.db.all("SELECT id FROM alerts WHERE next_retry_at IS NOT NULL AND next_retry_at <= ?", (time.time(),)):
                    self.enqueue(row["id"])
                await asyncio.sleep(self.poll_s)
        finally:
            worker.cancel()
            if people is not None:
                people.cancel()
            await asyncio.gather(worker, *([people] if people is not None else []), return_exceptions=True)

    async def _worker(self) -> None:
        while True:
            alert_id = await self._queue.get()
            try:
                await self._deliver(alert_id)
            except asyncio.CancelledError:
                raise
            except Exception:
                log.exception("notify: delivering alert %d failed", alert_id)
            finally:
                self._queued.discard(alert_id)
                if self._queue.empty():
                    self._idle.set()

    async def _deliver(self, alert_id: int) -> None:
        row = self.db.one("SELECT * FROM alerts WHERE id=?", (alert_id,))
        if row is None or not row["fired"]:
            return
        deliveries = loads(row["deliveries"], [])
        open_ = [d for d in deliveries if d.get("state") in ("pending", "retry")]
        if not open_:
            self.db.execute("UPDATE alerts SET next_retry_at=NULL WHERE id=?", (alert_id,))
            return
        title, body, attach = await self._compose(row)
        picture: tuple[str, str, Path | None] | None = None
        enabled = {t.name for t in self._doc().system.alert_targets if t.enabled}
        for d in open_:
            now = time.time()
            d["at"] = int(now)
            if d["target"] not in enabled:
                d.update(state="skipped", error="target_disabled")
                continue
            if d.get("kind") == "picture":
                if picture is None and self.compose_picture is not None:
                    picture = await self.compose_picture(row)
                if picture is None:
                    d.update(state="skipped", error="no_picture")
                    continue
                ok, error = await self.send_text(d["target"], *picture)
            else:
                ok, error = await self.send_text(d["target"], title, body, attach)
            d["attempts"] = int(d.get("attempts", 0)) + 1
            if ok:
                d.update(state="sent", error=None)
            elif error in ("secret_missing", "unknown_target", "invalid_address"):
                d.update(state="failed", error=error)  # sending again cannot help
            elif d["attempts"] > len(self.retry_delays):
                d.update(state="gave_up", error=error)
            else:
                d.update(state="retry", error=error, due=now + self.retry_delays[d["attempts"] - 1])
            log.info("notify: alert %d to %s: %s%s", alert_id, d["target"], d["state"], f" ({error})" if error else "")
        retry = [d["due"] for d in deliveries if d.get("state") == "retry" and d.get("due")]
        # A press's picture follow-up may have been added while these were being sent (doorbell_shot.py): keep it, send it next.
        added = loads(self.db.scalar("SELECT deliveries FROM alerts WHERE id=?", (alert_id,)), [])[len(deliveries):]
        if any(d.get("state") == "pending" for d in added):
            retry.append(time.time())
            asyncio.get_running_loop().call_soon(self.enqueue, alert_id)
        self.db.execute(
            "UPDATE alerts SET deliveries=?, next_retry_at=? WHERE id=?", (dumps(deliveries + added), min(retry) if retry else None, alert_id)
        )
