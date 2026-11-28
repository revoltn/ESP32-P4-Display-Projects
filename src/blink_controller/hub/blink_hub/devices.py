"""Displays: registry, keys, heartbeat and health (FR-HUB-09, FR-HEALTH-01).

Each display has its own key, kept in the private secrets file. The table here holds what the
display told the hub about itself and when it was last heard from.
"""

from __future__ import annotations

import asyncio
import hashlib
import hmac
import logging
import re
import secrets as pysecrets
import time
from typing import Any

from . import messages
from .config import ConfigStore, SecretsStore
from .config_models import DEVICE_ID_PATTERN
from .db import Database, dumps, loads
from .events import EventBus, EventStore, iso_utc
from .settings import Settings

log = logging.getLogger(__name__)

_DEVICE_ID = re.compile(DEVICE_ID_PATTERN)
_DUMMY_KEY = pysecrets.token_bytes(32)
_SEEN_WRITE_GAP_S = 10.0
LOG_KEEP_DAYS = 60
METRICS_KEEP_DAYS = 30
_PRUNE_EVERY_S = 3600.0


def new_key() -> str:
    """A key short enough to type on the display's touch screen, long enough to resist guessing."""
    return pysecrets.token_urlsafe(18)


class DeviceRegistry:
    def __init__(self, settings: Settings, db: Database, secrets: SecretsStore, config: ConfigStore, events: EventStore, bus: EventBus) -> None:
        self.settings, self.db, self.secrets, self.config, self.events, self.bus = settings, db, secrets, config, events, bus
        self._sockets: dict[str, int] = {}
        self._seen: dict[str, float] = {}
        self._seen_written: dict[str, float] = {}
        self._online: set[str] = set()
        self._cmd_id = int(time.time()) % 100000
        self.cmd_results: dict[str, list[dict[str, Any]]] = {}
        self._pruned_at = 0.0

    # ---- start-up -----------------------------------------------------------------------------------

    def bootstrap(self) -> None:
        """Seed keys named in the environment, and make every keyed display visible."""
        self.db.execute("UPDATE devices SET online=0")
        self._online.clear()
        for device_id, key in self.settings.parsed_device_keys().items():
            if not _DEVICE_ID.match(device_id):
                raise ValueError(f"device id {device_id!r} in BLINK_HUB_DEVICE_KEYS is not valid")
            if self.secrets.device_key(device_id) is None:
                self.secrets.set_device_key(device_id, key)
                log.info("devices: stored the key for %s from the environment", device_id)
        for device_id in self.secrets.device_ids():
            self._ensure_row(device_id)
            self.config.ensure_device(device_id)

    # ---- keys ---------------------------------------------------------------------------------------

    def authenticate(self, device_id: str | None, key: str | None) -> bool:
        """Constant-time check of ``X-Device-Id`` + ``X-Api-Key``. Unknown ids cost the same."""
        expected = self.secrets.device_key(device_id) if device_id else None
        given = hashlib.sha256((key or "").encode("utf-8", "replace")).digest()
        if expected is None:
            hmac.compare_digest(given, hashlib.sha256(_DUMMY_KEY).digest())
            return False
        return hmac.compare_digest(given, hashlib.sha256(expected.encode("utf-8")).digest())

    def create(self, device_id: str, name: str | None = None, key: str | None = None) -> str:
        if not _DEVICE_ID.match(device_id):
            raise ValueError("device id must be 1-64 letters, digits, '-' or '_'")
        if self.secrets.device_key(device_id) is not None:
            raise KeyError(device_id)
        key = key or new_key()
        self.secrets.set_device_key(device_id, key)
        self._ensure_row(device_id)
        self.config.ensure_device(device_id, name)
        self.events.record_system("device_added", f"Display {device_id} added", data={"device": device_id})
        return key

    def rotate_key(self, device_id: str) -> str:
        if self.secrets.device_key(device_id) is None:
            raise KeyError(device_id)
        key = new_key()
        self.secrets.set_device_key(device_id, key)
        self.events.record_system("device_key_changed", f"Display {device_id} has a new key", data={"device": device_id})
        return key

    def delete(self, device_id: str) -> bool:
        found = self.secrets.delete_device_key(device_id)
        self.db.execute("DELETE FROM devices WHERE id=?", (device_id,))
        self.db.execute("DELETE FROM device_log WHERE device_id=?", (device_id,))
        self.db.execute("DELETE FROM device_metrics WHERE device_id=?", (device_id,))
        self.config.remove_device(device_id)
        if found:
            self.events.record_system("device_removed", f"Display {device_id} removed", data={"device": device_id})
        return found

    # ---- contact ------------------------------------------------------------------------------------

    def touch(self, device_id: str, ip: str | None = None) -> None:
        """Any authenticated request counts as contact."""
        now = time.time()
        self._seen[device_id] = now
        if now - self._seen_written.get(device_id, 0) >= _SEEN_WRITE_GAP_S:
            self._seen_written[device_id] = now
            self.db.execute("UPDATE devices SET last_seen_at=?, ip=COALESCE(?, ip) WHERE id=?", (now, ip, device_id))
        self._set_online(device_id, True)

    def register(self, device_id: str, info: dict[str, Any], ip: str | None) -> None:
        now = time.time()
        self._ensure_row(device_id)
        self.db.execute(
            "UPDATE devices SET registered_at=?, last_seen_at=?, ip=?, firmware=?, hardware=?, reset_reason=?, caps=? WHERE id=?",
            (now, now, ip, info.get("firmware"), info.get("hardware"), info.get("reset_reason"),
             dumps(info.get("capabilities") or {}), device_id),
        )
        self._seen[device_id] = self._seen_written[device_id] = now
        # A display reset is a drive unplug for the Sync Module, so every start is on the record.
        self.events.record_system(
            "device_registered",
            f"Display {device_id} started (firmware {info.get('firmware') or '?'}, reset: {info.get('reset_reason') or '?'})",
            data={"device": device_id, "firmware": info.get("firmware"), "reset_reason": info.get("reset_reason"), "ip": ip},
        )
        self._set_online(device_id, True)

    def socket_opened(self, device_id: str) -> None:
        self._sockets[device_id] = self._sockets.get(device_id, 0) + 1
        self.touch(device_id)

    def socket_closed(self, device_id: str) -> None:
        self._sockets[device_id] = max(0, self._sockets.get(device_id, 0) - 1)

    def heartbeat(self, device_id: str, status: dict[str, Any]) -> None:
        """Store a ``status`` message and note changes worth an event."""
        now = time.time()
        self._seen[device_id] = self._seen_written[device_id] = now
        row = self.db.one("SELECT health FROM devices WHERE id=?", (device_id,))
        before = loads(row["health"] if row else None, {})
        after = self._health(status)
        self.db.execute(
            "UPDATE devices SET status=?, status_at=?, last_seen_at=?, health=? WHERE id=?",
            (dumps(status), now, now, dumps(after), device_id),
        )
        self._set_online(device_id, True)
        self._store_metrics(device_id, now, status)
        if before.get("sd_ok") is not False and after.get("sd_ok") is False:
            self.events.record_system("card_error", f"Display {device_id} reports a card error", data={"device": device_id})
        elif before.get("sd_ok") is False and after.get("sd_ok") is True:
            self.events.record_system("card_ok", f"Display {device_id}: the card works again", data={"device": device_id})
        if not before.get("low_space") and after.get("low_space"):
            self.events.record_system(
                "card_low_space", f"Display {device_id}: the card has {after.get('free_mb')} MB free",
                data={"device": device_id, "free_mb": after.get("free_mb")},
            )

    def _health(self, status: dict[str, Any]) -> dict[str, Any]:
        sd = status.get("sd") or {}
        usb = status.get("usb") or {}
        free_mb = sd.get("free_mb")
        warn_mb = self.config.doc.system.card.warn_free_gb * 1024
        return {
            "sd_ok": sd.get("ok"),
            "free_mb": free_mb,
            "low_space": bool(isinstance(free_mb, (int, float)) and free_mb < warn_mb),
            "usb_state": usb.get("state"),
            "pending": (status.get("clips") or {}).get("pending"),
        }

    def journal(self, device_id: str, code: str, msg: str, level: str, ts: float | None) -> None:
        """Every line goes into the display's log; warnings and errors also become system events."""
        now = time.time()
        when = ts if ts and 1_600_000_000 < ts < now + 86400 else now
        self.db.execute(
            "INSERT INTO device_log (device_id, ts, received, level, code, message) VALUES (?, ?, ?, ?, ?, ?)",
            (device_id, when, now, level, code, msg or code),
        )
        self._prune(now)
        if level in ("warn", "error"):
            self.events.record_system(
                f"device_{code}"[:64], f"Display {device_id}: {msg or code}", data={"device": device_id, "level": level}, ts=ts
            )

    def _store_metrics(self, device_id: str, now: float, status: dict[str, Any]) -> None:
        wifi = status.get("wifi") or {}
        heap = status.get("heap") or {}
        live = status.get("live") or {}
        usb = status.get("usb") or {}

        def num(v: Any) -> int | None:
            return int(v) if isinstance(v, (int, float)) and not isinstance(v, bool) else None

        def flag(v: Any) -> int | None:
            return None if v is None else (1 if v else 0)

        self.db.execute(
            "INSERT INTO device_metrics (device_id, ts, rssi, rssi_min, rssi_max, drops, down_s, uptime, int_free, int_min,"
            " live, amp, ps, usb_state) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (device_id, now, num(wifi.get("rssi")), num(wifi.get("rssi_min")), num(wifi.get("rssi_max")),
             num(wifi.get("drops")), num(wifi.get("down_s")), num(status.get("uptime")), num(heap.get("int_free")),
             num(heap.get("int_min")), flag(live.get("active")), flag(live.get("amp")), flag(wifi.get("ps")),
             usb.get("state") if isinstance(usb.get("state"), str) else None),
        )
        self._prune(now)

    def _prune(self, now: float) -> None:
        if now - self._pruned_at < _PRUNE_EVERY_S:
            return
        self._pruned_at = now
        self.db.execute("DELETE FROM device_log WHERE ts < ?", (now - LOG_KEEP_DAYS * 86400,))
        self.db.execute("DELETE FROM device_metrics WHERE ts < ?", (now - METRICS_KEEP_DAYS * 86400,))

    def log(self, device_id: str, limit: int = 200, before: float | None = None, level: str | None = None) -> list[dict[str, Any]]:
        """Newest first."""
        sql = "SELECT ts, received, level, code, message FROM device_log WHERE device_id=?"
        args: list[Any] = [device_id]
        if before is not None:
            sql += " AND ts < ?"
            args.append(before)
        if level == "warn":
            sql += " AND level IN ('warn', 'error')"
        elif level == "error":
            sql += " AND level = 'error'"
        sql += " ORDER BY ts DESC, id DESC LIMIT ?"
        args.append(limit)
        return [
            {"ts": r["ts"], "at": iso_utc(r["ts"]), "level": r["level"], "code": r["code"], "message": r["message"]}
            for r in self.db.all(sql, args)
        ]

    def metrics(self, device_id: str, since: float) -> dict[str, Any]:
        """Heartbeat figures since `since`, oldest first, plus a Wi-Fi summary."""
        rows = self.db.all(
            "SELECT ts, rssi, rssi_min, rssi_max, drops, down_s, uptime, int_free, int_min, live, amp, ps, usb_state"
            " FROM device_metrics WHERE device_id=? AND ts >= ? ORDER BY ts", (device_id, since),
        )
        points = [dict(r) for r in rows]
        drops = 0
        prev: dict[str, Any] | None = None
        for p in points:
            # the counter restarts with the display; a smaller value means a reboot in between
            if prev is not None and p["drops"] is not None and prev["drops"] is not None:
                drops += p["drops"] - prev["drops"] if p["drops"] >= prev["drops"] else p["drops"]
            prev = p
        rssi = [p["rssi"] for p in points if p["rssi"] is not None]
        lows = [p["rssi_min"] for p in points if p["rssi_min"] is not None]
        return {
            "points": points,
            "summary": {
                "samples": len(points),
                "drops": drops,
                "rssi_avg": round(sum(rssi) / len(rssi), 1) if rssi else None,
                "rssi_min": min(lows) if lows else (min(rssi) if rssi else None),
                "rssi_max": max(rssi) if rssi else None,
            },
        }

    # ---- commands -----------------------------------------------------------------------------------

    def send_cmd(self, device_id: str, op: str) -> int:
        """Queue a command on the display's events socket. Raises LookupError when it is not connected."""
        if self._sockets.get(device_id, 0) <= 0:
            raise LookupError(device_id)
        self._cmd_id += 1
        self.bus.publish(messages.CmdMsg(id=self._cmd_id, op=op), to=("device",), device_id=device_id)
        return self._cmd_id

    def cmd_result(self, device_id: str, cmd_id: int, ok: bool, detail: str) -> None:
        results = self.cmd_results.setdefault(device_id, [])
        results.append({"id": cmd_id, "ok": ok, "detail": detail, "at": time.time()})
        del results[:-20]

    # ---- online / offline ---------------------------------------------------------------------------

    def is_online(self, device_id: str, now: float | None = None) -> bool:
        now = time.time() if now is None else now
        if self._sockets.get(device_id, 0) > 0:
            return True
        return now - self._seen.get(device_id, 0) < self.settings.device_offline_after_s

    def _set_online(self, device_id: str, online: bool) -> None:
        if (device_id in self._online) == online:
            return
        (self._online.add if online else self._online.discard)(device_id)
        cur = self.db.execute("UPDATE devices SET online=? WHERE id=? AND online<>?", (1 if online else 0, device_id, 1 if online else 0))
        if cur.rowcount:
            self.bus.publish(messages.DeviceMsg(id=device_id, online=online))
            self.events.record_system(
                "device_online" if online else "device_offline",
                f"Display {device_id} is {'online' if online else 'offline'}",
                data={"device": device_id},
            )

    def check_offline(self) -> None:
        now = time.time()
        for device_id in list(self._online):
            if not self.is_online(device_id, now):
                self._set_online(device_id, False)

    async def watch(self, interval: float = 15.0) -> None:
        while True:
            await asyncio.sleep(interval)
            try:
                self.check_offline()
            except Exception:
                log.exception("devices: offline check failed")

    # ---- reading ------------------------------------------------------------------------------------

    def _ensure_row(self, device_id: str) -> None:
        self.db.execute("INSERT OR IGNORE INTO devices (id, created_at) VALUES (?, ?)", (device_id, time.time()))

    def to_api(self, row) -> dict[str, Any]:
        device_id = row["id"]
        entry = self.config.doc.esp_devices.get(device_id)
        return {
            "id": device_id,
            "name": entry.name if entry else device_id,
            "online": bool(row["online"]),
            "connected": self._sockets.get(device_id, 0) > 0,
            "last_seen": iso_utc(row["last_seen_at"]),
            "last_seen_ts": row["last_seen_at"],
            "registered_at": iso_utc(row["registered_at"]),
            "ip": row["ip"],
            "firmware": row["firmware"],
            "hardware": row["hardware"],
            "reset_reason": row["reset_reason"],
            "caps": loads(row["caps"], {}),
            "status": loads(row["status"], None),
            "status_at": iso_utc(row["status_at"]),
            "health": loads(row["health"], {}),
            "cmd_results": self.cmd_results.get(device_id, [])[-5:],
        }

    def list(self) -> list[dict[str, Any]]:
        return [self.to_api(r) for r in self.db.all("SELECT * FROM devices ORDER BY id")]

    def get(self, device_id: str) -> dict[str, Any] | None:
        row = self.db.one("SELECT * FROM devices WHERE id=?", (device_id,))
        return None if row is None else self.to_api(row)
