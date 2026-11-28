"""Events: the in-process bus that feeds the WebSockets, and the event records in SQLite.

The bus carries hints, not state. A client that misses a message (slow socket, reconnect) loses
nothing: every message tells it to refetch something that the REST API holds.
"""

from __future__ import annotations

import asyncio
import logging
import time
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from typing import Any, Iterable

from pydantic import BaseModel

from . import API_PREFIX, ids, messages, tzrule
from .db import Database, dumps, loads

log = logging.getLogger(__name__)

QUEUE_SIZE = 64
CAMERA_KINDS = ("motion", "doorbell")
# A clip whose recording ended within this many seconds of the hub filing it is "fresh": its tile gets the quiet
# clip highlight. An older one (a backlog after an outage, a re-upload) never does.
FRESH_CLIP_S = 180.0
# Unread for one user: newer than their "mark all reviewed" and not reviewed by them one by one.
# Parameters: the user's read_before, the user.
UNREAD_SQL = "(ts > ? AND NOT EXISTS (SELECT 1 FROM json_each(events.reviewed_by) WHERE value = ?))"
# The timeline (GET /timeline): at most this many rows per answer, newest kept; the answer says when it cut.
TIMELINE_CAP = 5000
# The longest range the timeline answers, and how far before a range a clip may start and still reach into it
# (Blink clips are under a minute; a clip that started this long before ``since`` is not looked for).
TIMELINE_MAX_SPAN_S = 31 * 86400
TIMELINE_LOOKBACK_S = 900.0


# ---- bus ----------------------------------------------------------------------------------------


@dataclass(eq=False)
class Subscription:
    audience: str  # "device" or "web"
    device_id: str | None = None
    queue: asyncio.Queue = field(default_factory=lambda: asyncio.Queue(maxsize=QUEUE_SIZE))
    overflowed: bool = False


class EventBus:
    def __init__(self) -> None:
        self._subs: set[Subscription] = set()
        self._loop: asyncio.AbstractEventLoop | None = None

    def bind(self, loop: asyncio.AbstractEventLoop) -> None:
        self._loop = loop

    def subscribe(self, audience: str, device_id: str | None = None) -> Subscription:
        sub = Subscription(audience=audience, device_id=device_id)
        self._subs.add(sub)
        return sub

    def unsubscribe(self, sub: Subscription) -> None:
        self._subs.discard(sub)

    def count(self, audience: str) -> int:
        return sum(1 for s in self._subs if s.audience == audience)

    def publish(self, msg: BaseModel, *, to: Iterable[str] | None = None, device_id: str | None = None) -> None:
        """Queue a message for every matching socket. Safe to call from any thread.

        ``to`` limits the audiences ("device", "web"); by default a message goes wherever its type
        is allowed. ``device_id`` addresses one display.
        """
        loop = self._loop
        if loop is not None:
            try:
                running = asyncio.get_running_loop()
            except RuntimeError:
                running = None
            if running is not loop:
                loop.call_soon_threadsafe(self._deliver, msg, tuple(to) if to else None, device_id)
                return
        self._deliver(msg, tuple(to) if to else None, device_id)

    def _deliver(self, msg: BaseModel, to: tuple[str, ...] | None, device_id: str | None) -> None:
        kind = getattr(msg, "t", "")
        payload = msg.model_dump_json(exclude_none=True)
        for sub in list(self._subs):
            if to is not None and sub.audience not in to:
                continue
            allowed = messages.DEVICE_TYPES if sub.audience == "device" else messages.WEB_TYPES
            if kind not in allowed:
                continue
            if device_id is not None and sub.audience == "device" and sub.device_id != device_id:
                continue
            try:
                sub.queue.put_nowait(payload)
            except asyncio.QueueFull:
                # The socket is not keeping up. Its handler closes it; the client reconnects.
                sub.overflowed = True


# ---- records ------------------------------------------------------------------------------------


def iso_utc(ts: float | None) -> str | None:
    if ts is None:
        return None
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def iso_local(ts: float | None, zone: str) -> str | None:
    if ts is None:
        return None
    return datetime.fromtimestamp(ts, tz=tzrule.get_zone(zone)).isoformat(timespec="seconds")


class EventStore:
    def __init__(self, db: Database, bus: EventBus) -> None:
        self.db = db
        self.bus = bus

    # ---- writing --------------------------------------------------------------------------------

    def record_system(
        self,
        code: str,
        message: str,
        *,
        data: dict[str, Any] | None = None,
        camera_id: str | None = None,
        ts: float | None = None,
    ) -> str:
        """A system event: device link, drive, storage, configuration, retention."""
        now = time.time()
        event_id = ids.event_id()
        self.db.execute(
            "INSERT INTO events (id, ts, created_at, kind, source, camera_id, code, message, data) "
            "VALUES (?, ?, ?, 'system', 'system', ?, ?, ?, ?)",
            (event_id, ts if ts is not None else now, now, camera_id, code, message[:500], dumps(data or {})),
        )
        log.info("event %s: %s", code, message)
        self.bus.publish(
            messages.EventMsg(event=event_id, kind="system", camera=camera_id, ts=int(ts if ts is not None else now)),
            to=("web",),
        )
        return event_id

    def insert_clip_event(self, conn, *, clip_id: int, camera_id: str, start: float, duration: float | None, kind: str = "motion") -> str:
        """Insert the event for a filed clip. Runs inside the caller's transaction."""
        event_id = ids.event_id()
        end = start + duration if duration else None
        conn.execute(
            "INSERT INTO events (id, ts, end_ts, created_at, kind, source, camera_id, clip_id, severity) "
            "VALUES (?, ?, ?, ?, ?, 'clip', ?, ?, 'detection')",
            (event_id, start, end, time.time(), kind, camera_id, clip_id),
        )
        return event_id

    def record_push_event(self, *, camera_id: str, kind: str, ts: float, data: dict[str, Any] | None = None) -> str:
        """The event for a doorbell press heard through Blink's push channel: no clip, source ``push``.

        Announced like any camera event (``event`` message); the caller sends the ``doorbell`` message.
        """
        event_id = ids.event_id()
        self.db.execute(
            "INSERT INTO events (id, ts, created_at, kind, source, camera_id, severity, data) "
            "VALUES (?, ?, ?, ?, 'push', ?, 'detection', ?)",
            (event_id, ts, time.time(), kind, camera_id, dumps(data or {})),
        )
        self.announce(event_id)
        return event_id

    def push_press_near(self, camera_id: str, ts: float, window_s: float) -> bool:
        """Was a doorbell press heard for this camera within ``window_s`` of ``ts`` (before or after)?"""
        return bool(self.db.scalar(
            "SELECT 1 FROM events WHERE kind='doorbell' AND source='push' AND camera_id=? AND ts > ? AND ts < ? LIMIT 1",
            (camera_id, ts - window_s, ts + window_s),
        ))

    def announce(self, event_id: str) -> None:
        row = self.db.one("SELECT id, kind, camera_id, ts, end_ts, source FROM events WHERE id=?", (event_id,))
        if row is None:
            return
        to = ("web",) if row["kind"] == "system" else None
        src = row["source"] if row["source"] in ("clip", "push") else None
        fresh = None
        if src == "clip" and row["kind"] == "motion":
            ended = row["end_ts"] if row["end_ts"] is not None else row["ts"]
            fresh = True if time.time() - float(ended) <= FRESH_CLIP_S else None
        self.bus.publish(
            messages.EventMsg(event=row["id"], kind=row["kind"], camera=row["camera_id"], ts=int(row["ts"]), src=src, fresh=fresh),
            to=to,
        )

    def set_pinned(self, event_id: str, pinned: bool) -> bool:
        cur = self.db.execute("UPDATE events SET pinned=? WHERE id=?", (1 if pinned else 0, event_id))
        if cur.rowcount:
            self.bus.publish(messages.EventUpdatedMsg(event=event_id, change="pinned"))
        return bool(cur.rowcount)

    def set_reviewed(self, event_id: str, user: str, reviewed: bool) -> bool:
        with self.db.transaction() as conn:
            row = conn.execute("SELECT reviewed_by FROM events WHERE id=?", (event_id,)).fetchone()
            if row is None:
                return False
            users = [u for u in loads(row["reviewed_by"], []) if u != user]
            if reviewed:
                users.append(user)
            conn.execute("UPDATE events SET reviewed_by=? WHERE id=?", (dumps(users), event_id))
        self.bus.publish(messages.EventUpdatedMsg(event=event_id, change="reviewed"))
        return True

    def set_analysis(self, event_id: str, analysis: dict[str, Any], labels: dict[str, dict[str, Any]] | None = None) -> bool:
        """Store ``analysis`` in the event's data and replace its label rows, together. False if the event is gone."""
        with self.db.transaction() as conn:
            row = conn.execute("SELECT data FROM events WHERE id=?", (event_id,)).fetchone()
            if row is None:
                return False
            data = loads(row["data"], {})
            data["analysis"] = analysis
            conn.execute("UPDATE events SET data=? WHERE id=?", (dumps(data), event_id))
            conn.execute("DELETE FROM event_labels WHERE event_id=?", (event_id,))
            for label, found in (labels or {}).items():
                conn.execute(
                    "INSERT INTO event_labels (event_id, label, score, frames) VALUES (?, ?, ?, ?)",
                    (event_id, label, found["score"], found["frames"]),
                )
        return True

    def get_analysis(self, event_id: str) -> dict[str, Any] | None:
        row = self.db.one("SELECT data FROM events WHERE id=?", (event_id,))
        return None if row is None else loads(row["data"], {}).get("analysis")

    def read_before(self, user: str) -> float:
        value = self.db.scalar("SELECT read_before FROM user_state WHERE user=?", (user,))
        return float(value or 0.0)

    def mark_all_read(self, user: str, before: float) -> float:
        """Everything up to ``before`` counts as read for ``user`` (never moves backwards). Returns the new mark."""
        self.db.execute(
            "INSERT INTO user_state (user, read_before) VALUES (?, ?) "
            "ON CONFLICT(user) DO UPDATE SET read_before=MAX(read_before, excluded.read_before)",
            (user, before),
        )
        return self.read_before(user)

    def unread_count(self, user: str, *, severity: str | None = None) -> int:
        """Camera events newer than the user's mark that they have not reviewed one by one."""
        sql = "SELECT COUNT(*) FROM events WHERE kind <> 'system' AND " + UNREAD_SQL
        args: list[Any] = [self.read_before(user), user]
        if severity:
            sql += " AND severity = ?"
            args.append(severity)
        return int(self.db.scalar(sql, args))

    # ---- reading --------------------------------------------------------------------------------

    def get_row(self, event_id: str):
        return self.db.one("SELECT * FROM events WHERE id=?", (event_id,))

    def list_rows(
        self,
        *,
        kinds: Iterable[str] | None = CAMERA_KINDS,
        cameras: Iterable[str] | None = None,
        since: float | None = None,
        until: float | None = None,
        pinned: bool | None = None,
        reviewed: bool | None = None,
        severity: str | None = None,
        labels: Iterable[str] | None = None,
        unread_for: str | None = None,
        unread: bool = True,
        before: tuple[float, str] | None = None,
        limit: int = 50,
    ) -> list:
        where: list[str] = []
        args: list[Any] = []
        if kinds is not None:
            kinds = list(kinds)
            where.append(f"kind IN ({','.join('?' * len(kinds))})")
            args += kinds
        if cameras:
            cameras = list(cameras)
            where.append(f"camera_id IN ({','.join('?' * len(cameras))})")
            args += cameras
        if since is not None:
            where.append("ts >= ?")
            args.append(since)
        if until is not None:
            where.append("ts < ?")
            args.append(until)
        if pinned is not None:
            where.append("pinned = ?")
            args.append(1 if pinned else 0)
        if reviewed is not None:
            where.append("reviewed_by <> '[]'" if reviewed else "reviewed_by = '[]'")
        if severity:
            where.append("severity = ?")
            args.append(severity)
        if labels:
            labels = list(labels)
            where.append(f"id IN (SELECT event_id FROM event_labels WHERE label IN ({','.join('?' * len(labels))}))")
            args += labels
        if unread_for is not None:
            where.append(UNREAD_SQL if unread else f"NOT {UNREAD_SQL}")
            args += [self.read_before(unread_for), unread_for]
        if before is not None:
            where.append("(ts < ? OR (ts = ? AND id < ?))")
            args += [before[0], before[0], before[1]]
        sql = "SELECT * FROM events"
        if where:
            sql += " WHERE " + " AND ".join(where)
        sql += " ORDER BY ts DESC, id DESC LIMIT ?"
        args.append(limit)
        return self.db.all(sql, args)

    def timeline_rows(
        self,
        *,
        since: float,
        until: float,
        cameras: Iterable[str] | None = None,
        limit: int = TIMELINE_CAP,
        ascending: bool = False,
    ) -> tuple[list[dict[str, Any]], dict[str, int]]:
        """Camera events that overlap ``[since, until)``: compact rows for the timeline, and a count per camera.

        An event overlaps when it starts before ``until`` and ends (``end_ts``, else its start) at or after
        ``since``. One statement for the rows (labels, the fired alert and the clip come from correlated lookups on
        their own indexes: ``event_labels`` by its key, ``alerts`` by ``UNIQUE (event_id, rule_id)``, ``clips`` by
        id) and one for the counts; both walk ``events_kind`` or, with cameras, ``events_camera``.
        """
        where = [
            "e.kind IN ('motion', 'doorbell')",
            "e.ts < ?", "e.ts >= ?", "COALESCE(e.end_ts, e.ts) >= ?",
        ]
        args: list[Any] = [until, since - TIMELINE_LOOKBACK_S, since]
        if cameras:
            cameras = list(cameras)
            where.append(f"e.camera_id IN ({','.join('?' * len(cameras))})")
            args += cameras
        clause = " AND ".join(where)
        order = "ASC" if ascending else "DESC"
        rows = self.db.all(
            "SELECT e.id, e.camera_id, e.ts, e.end_ts, e.kind, e.source, e.thumb, c.duration_s, "
            "  (c.id IS NOT NULL AND c.rel_path IS NOT NULL AND c.deleted_at IS NULL) AS has_clip, "
            "  json_extract(e.data, '$.analysis.state') AS a_state, "
            "  json_extract(e.data, '$.analysis.skipped') AS a_skipped, "
            "  (SELECT a.title FROM alerts a WHERE a.event_id = e.id AND a.fired = 1 ORDER BY a.id LIMIT 1) AS alert_title, "
            "  EXISTS (SELECT 1 FROM alerts a WHERE a.event_id = e.id AND a.fired = 1) AS alerted, "
            "  (SELECT json_group_array(json_array(l.label, l.score)) FROM event_labels l WHERE l.event_id = e.id) AS labels "
            f"FROM events e LEFT JOIN clips c ON c.id = e.clip_id WHERE {clause} "
            f"ORDER BY e.ts {order}, e.id {order} LIMIT ?",
            [*args, limit],
        )
        counts = {
            r["camera_id"] or "": int(r["n"])
            for r in self.db.all(f"SELECT e.camera_id, COUNT(*) AS n FROM events e WHERE {clause} GROUP BY e.camera_id", args)
        }
        out = []
        for r in rows:
            start = float(r["ts"])
            end = r["end_ts"]
            if end is None and r["duration_s"]:
                end = start + float(r["duration_s"])
            labels = sorted(
                ({"label": str(label), "score": round(float(score), 3)} for label, score in loads(r["labels"], [])),
                key=lambda x: (-x["score"], x["label"]),
            )
            if r["a_skipped"]:
                analysis = "skipped"
            elif r["a_state"] in ("done", "running"):
                analysis = r["a_state"]
            else:
                analysis = "none"
            out.append({
                "id": r["id"], "camera": r["camera_id"], "start": start, "end": max(start, float(end)) if end is not None else start,
                "kind": r["kind"], "source": r["source"], "labels": labels, "analysis": analysis,
                "alert": bool(r["alerted"]), "title": r["alert_title"], "thumb": bool(r["thumb"]), "clip": bool(r["has_clip"]),
            })
        return out, counts

    def alert_records(self, event_id: str) -> list[dict[str, Any]]:
        """What the alert rules did with this event, fired or held back (the API's ``notifications``)."""
        return [
            {
                "rule": a["rule_id"], "fired": bool(a["fired"]), "reason": a["reason"], "title": a["title"],
                "label": a["label"], "at": int(a["created_at"]), "deliveries": loads(a["deliveries"], []),
            }
            for a in self.db.all("SELECT * FROM alerts WHERE event_id=? ORDER BY id", (event_id,))
        ]

    def to_api(
        self, row, *, zone: str, retention_days: dict[str, int], share_network_path: str = "",
        user: str | None = None, read_before: float = 0.0,
    ) -> dict[str, Any]:
        """The event record shape from the code study (4.4), plus what a list view needs.

        ``user`` (with their ``read_before``) fills ``unread``; without it ``unread`` is null.
        """
        event_id = row["id"]
        clip = None
        if row["clip_id"] is not None:
            c = self.db.one("SELECT * FROM clips WHERE id=?", (row["clip_id"],))
            if c is not None and c["rel_path"] and c["deleted_at"] is None:
                clip = {
                    "path": c["rel_path"],
                    "bytes": c["size"],
                    "duration_s": c["duration_s"],
                    "codec": c["codec"],
                    "width": c["width"],
                    "height": c["height"],
                    "has_audio": bool(c["has_audio"]),
                    "sha256": c["sha256"],
                    "url": f"{API_PREFIX}/events/{event_id}/clip",
                    "network_path": _network_path(share_network_path, c["rel_path"]),
                }
        stills = [
            {
                "id": s["id"], "t_s": s["t_s"], "role": s["role"], "width": s["width"], "height": s["height"],
                "url": f"{API_PREFIX}/stills/{s['id']}",
            }
            for s in self.db.all("SELECT * FROM stills WHERE event_id=? ORDER BY t_s, id", (event_id,))
        ]
        reviewed_by = loads(row["reviewed_by"], [])
        data = loads(row["data"], {})
        retain_until = None
        if row["kind"] != "system" and not row["pinned"]:
            days = retention_days.get(row["severity"] or "detection", retention_days.get("detection", 10))
            retain_until = (datetime.fromtimestamp(row["ts"], tz=timezone.utc) + timedelta(days=days)).strftime("%Y-%m-%d")
        return {
            "id": event_id,
            "kind": row["kind"],
            "camera_id": row["camera_id"],
            "source": row["source"],
            "ts": int(row["ts"]),
            "start": iso_utc(row["ts"]),
            "end": iso_utc(row["end_ts"]),
            "start_local": iso_local(row["ts"], zone),
            "clip": clip,
            "stills": stills,
            "thumb_url": f"{API_PREFIX}/events/{event_id}/thumb" if row["thumb"] else None,
            "analysis": data.get("analysis"),
            "labels": [
                {"label": r["label"], "score": r["score"], "frames": r["frames"]}
                for r in self.db.all("SELECT * FROM event_labels WHERE event_id=? ORDER BY label", (event_id,))
            ],
            "severity": row["severity"],
            "notifications": self.alert_records(event_id),
            "reviewed": bool(reviewed_by),
            "reviewed_by": reviewed_by,
            "unread": None if user is None or row["kind"] == "system" else (row["ts"] > read_before and user not in reviewed_by),
            "retain_until": retain_until,
            "pinned": bool(row["pinned"]),
            "code": row["code"],
            "message": row["message"],
            "data": {k: v for k, v in data.items() if k not in ("analysis", "notifications")},
        }


def _network_path(base: str, rel_path: str) -> str | None:
    if not base:
        return None
    if base.startswith("\\\\") or (len(base) > 1 and base[1] == ":"):
        return base.rstrip("\\/") + "\\" + rel_path.replace("/", "\\")
    return base.rstrip("/") + "/" + rel_path
