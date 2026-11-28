"""The audit log (kents_plan_v02 2.1): who signed in, with which role, and every change made through the web API.

One additive table, ``audit``, created here (no schema bump). Rows are written by the web listener's
gate (access.py), never by a route itself, so a new route cannot forget it: a state-changing
request (POST, PUT, PATCH, DELETE), a route declared ``audit=True`` (the ZIP export, the talk socket)
and every break-glass request each make one row, with the answer's status. Sign-ins are the first
request of a person per day (hub time zone) and every change of role seen for them.

Never stored: secret values, request bodies (a route adds only the fields it chooses with
``access.note``), passwords (the hub never sees one). Kept ``KEEP_DAYS``; the retention sweep prunes.
"""

from __future__ import annotations

import json
import logging
import time
from dataclasses import dataclass, field
from datetime import datetime
from typing import Any
from zoneinfo import ZoneInfo

from .db import Database

log = logging.getLogger(__name__)

KEEP_DAYS = 180
PAGE_MAX = 500

_SCHEMA = """
CREATE TABLE IF NOT EXISTS audit (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    ts          REAL NOT NULL,      -- UTC epoch
    user        TEXT NOT NULL,      -- sign-in name as the proxy sent it, or 'break-glass' for the local admin
    role        TEXT,               -- viewer | family | admin at the time
    ip          TEXT,               -- the client as the trusted proxy reported it, else the peer
    action      TEXT NOT NULL,      -- sign_in, role_changed, or the route's action name (e.g. event_delete)
    target      TEXT,               -- what it was done to: an event, camera, display, secret name, ...
    detail_json TEXT NOT NULL DEFAULT '{}'
);
CREATE INDEX IF NOT EXISTS audit_ts ON audit (ts DESC, id DESC);
CREATE INDEX IF NOT EXISTS audit_user ON audit (user, ts DESC);
CREATE INDEX IF NOT EXISTS audit_action ON audit (action, ts DESC);
"""


def ensure(db: Database) -> None:
    for statement in _SCHEMA.split(";"):  # no ';' inside the comments above
        if statement.strip():
            db.execute(statement)


def prune(db: Database, now: float | None = None, days: int = KEEP_DAYS) -> int:
    """Delete rows older than ``days``; called by the retention sweep."""
    ensure(db)
    cutoff = (time.time() if now is None else now) - days * 86400
    return db.execute("DELETE FROM audit WHERE ts < ?", (cutoff,)).rowcount


@dataclass
class Seen:
    day: str
    role: str


@dataclass
class AuditLog:
    db: Database
    zone: Any = None  # a callable giving the hub's time zone name (system.timezone)
    _seen: dict[str, Seen] = field(default_factory=dict)

    def open(self) -> None:
        ensure(self.db)

    # ---- writing ------------------------------------------------------------------------------------

    def write(self, *, user: str, role: str | None, ip: str | None, action: str, target: str | None = None,
              detail: dict[str, Any] | None = None, ts: float | None = None) -> int:
        ts = time.time() if ts is None else ts
        text = json.dumps(detail or {}, separators=(",", ":"), sort_keys=True, default=str)
        if len(text) > 8000:
            text = json.dumps({"truncated": True, "keys": sorted((detail or {}).keys())[:50]})
        try:
            cur = self.db.execute(
                "INSERT INTO audit (ts, user, role, ip, action, target, detail_json) VALUES (?, ?, ?, ?, ?, ?, ?)",
                (ts, user[:200], role, (ip or None) and ip[:64], action[:64], target[:300] if target else None, text),
            )
        except Exception:  # an audit failure must never turn a good request into a 500
            log.exception("audit: could not write %s by %s", action, user)
            return 0
        return int(cur.lastrowid or 0)

    def _day(self, ts: float) -> str:
        name = self.zone() if callable(self.zone) else None
        try:
            zone = ZoneInfo(name) if name else None
        except Exception:
            zone = None
        return datetime.fromtimestamp(ts, zone).strftime("%Y-%m-%d")

    def seen(self, *, user: str, role: str, ip: str | None, detail: dict[str, Any] | None = None, now: float | None = None) -> str | None:
        """Record a sign-in as the hub sees it: the first request of a person per day, and each role change.

        Returns the action written (``sign_in`` or ``role_changed``), or None when nothing new was seen.
        """
        now = time.time() if now is None else now
        day = self._day(now)
        last = self._seen.get(user)
        if last is None:
            row = self.db.one(
                "SELECT ts, role FROM audit WHERE user=? AND action IN ('sign_in', 'role_changed') ORDER BY ts DESC, id DESC LIMIT 1",
                (user,),
            )
            if row is not None:
                last = Seen(day=self._day(row["ts"]), role=row["role"] or "")
        if last is not None and last.day == day and last.role == role:
            self._seen[user] = last
            return None
        action = "role_changed" if last is not None and last.role != role else "sign_in"
        info = dict(detail or {})
        if action == "role_changed":
            info["from"] = last.role if last is not None else None
        self.write(user=user, role=role, ip=ip, action=action, detail=info, ts=now)
        if len(self._seen) > 1000:
            self._seen.clear()
        self._seen[user] = Seen(day=day, role=role)
        return action

    # ---- reading ------------------------------------------------------------------------------------

    def list(self, *, user: str | None = None, action: str | None = None, since: float | None = None,
             until: float | None = None, before_id: int | None = None, limit: int = 100) -> list[dict[str, Any]]:
        where, params = [], []
        if user:
            where.append("user = ?")
            params.append(user)
        if action:
            names = [a.strip() for a in action.split(",") if a.strip()]
            where.append(f"action IN ({','.join('?' * len(names))})")
            params.extend(names)
        if since is not None:
            where.append("ts >= ?")
            params.append(since)
        if until is not None:
            where.append("ts < ?")
            params.append(until)
        if before_id is not None:
            where.append("id < ?")
            params.append(before_id)
        sql = "SELECT * FROM audit" + (f" WHERE {' AND '.join(where)}" if where else "") + " ORDER BY id DESC LIMIT ?"
        params.append(max(1, min(limit, PAGE_MAX)))
        out = []
        for r in self.db.all(sql, params):
            try:
                detail = json.loads(r["detail_json"] or "{}")
            except ValueError:
                detail = {}
            out.append({"id": r["id"], "ts": r["ts"], "user": r["user"], "role": r["role"], "ip": r["ip"],
                        "action": r["action"], "target": r["target"], "detail": detail})
        return out

    def users(self) -> list[str]:
        return [r["user"] for r in self.db.all("SELECT DISTINCT user FROM audit ORDER BY user")]

    def actions(self) -> list[str]:
        return [r["action"] for r in self.db.all("SELECT DISTINCT action FROM audit ORDER BY action")]
