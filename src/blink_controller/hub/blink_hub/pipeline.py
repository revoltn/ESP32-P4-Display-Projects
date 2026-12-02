"""What happens to a clip after it is filed (technical approach 5.3, step 6).

An explicit, ordered list of stages: stills (here), detection (detection.py), alerts (alerts.py).

One worker runs the stages for one clip at a time, in order, newest clip first (a fresh person clip
must not wait behind a backlog after an outage). A stage that fails is recorded and the remaining
stages still run; a later stage can see what failed in ``ctx.failed``. Clips whose pipeline did not
finish (hub stopped, crash) are queued again at start.

Stages do not publish. They append to ``ctx.outbox`` and the pipeline sends the messages after the
last stage, in the order a client wants them: the still, then the event update, then the alert (so
an alert's picture is already there when a display asks for it).
"""

from __future__ import annotations

import asyncio
import itertools
import logging
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Protocol

from pydantic import BaseModel

from . import messages
from .config import ConfigStore
from .db import Database
from .events import EventBus
from .media import MediaService, still_etag
from .settings import Settings

log = logging.getLogger(__name__)


@dataclass
class ClipContext:
    clip_id: int
    event_id: str
    camera_id: str
    clip_path: Path
    rel_path: str
    start_utc: float
    duration_s: float
    results: dict[str, Any] = field(default_factory=dict)  # stage name -> what it produced
    failed: list[str] = field(default_factory=list)
    outbox: list[BaseModel] = field(default_factory=list)

    def publish(self, msg: BaseModel) -> None:
        """Queue a message for the end of the pipeline run."""
        self.outbox.append(msg)


_SEND_ORDER = {"still": 0, "event_updated": 1, "alert": 2}


def ordered_outbox(outbox: list[BaseModel]) -> list[BaseModel]:
    """Still, then event updates, then alert; a camera's still and an event's update are sent once."""
    keep: dict[tuple, BaseModel] = {}
    for msg in outbox:
        if isinstance(msg, messages.StillMsg):
            keep[("still", msg.camera)] = msg  # the newest picture wins
        elif isinstance(msg, messages.EventUpdatedMsg):
            keep.setdefault(("event_updated", msg.event, msg.change), msg)
        else:
            keep[("other", id(msg))] = msg
    return sorted(keep.values(), key=lambda m: _SEND_ORDER.get(getattr(m, "t", ""), 3))


class Stage(Protocol):
    name: str

    async def run(self, ctx: ClipContext) -> None: ...


class StillsStage:
    """Stills from the clip, the event's thumbnail, and the camera's latest still (5.4)."""

    name = "stills"

    def __init__(self, settings: Settings, db: Database, config: ConfigStore, media: MediaService) -> None:
        self.settings, self.db, self.config, self.media = settings, db, config, media

    async def run(self, ctx: ClipContext) -> None:
        cfg = self.config.doc.system.detection.stills
        self._drop_existing(ctx.event_id)

        stem = Path(ctx.rel_path).stem
        day_rel = "/".join(Path(ctx.rel_path).parent.as_posix().split("/")[1:])  # <camera>/YYYY/MM/DD
        stills = await asyncio.to_thread(
            self.media.extract_stills, ctx.clip_path, camera_id=ctx.camera_id, clip_stem=stem,
            day_rel=day_rel, duration_s=ctx.duration_s, cfg=cfg,
        )
        best = next((s for s in stills if s.role == "best"), stills[0])
        best_path = self.settings.share_dir / best.rel_path
        has_thumb = await asyncio.to_thread(self.media.write_thumb, ctx.event_id, best_path)

        now = time.time()
        taken_at = ctx.start_utc + best.t_s
        with self.db.transaction() as conn:
            if conn.execute("SELECT 1 FROM events WHERE id=?", (ctx.event_id,)).fetchone() is None:
                # The event was deleted while its stills were being made (retention, or a user).
                for s in stills:
                    try:
                        (self.settings.share_dir / s.rel_path).unlink()
                    except OSError:
                        pass
                try:
                    self.media.thumb_path(ctx.event_id).unlink()
                except OSError:
                    pass
                return
            for s in stills:
                conn.execute(
                    "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, score, rel_path, "
                    "width, height, bytes, created_at) VALUES (?, ?, ?, ?, 'clip', ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (s.id, ctx.camera_id, ctx.event_id, ctx.clip_id, s.role, s.t_s, ctx.start_utc + s.t_s, s.score,
                     s.rel_path, s.width, s.height, s.bytes, now),
                )
            conn.execute("UPDATE events SET thumb=? WHERE id=?", (1 if has_thumb else 0, ctx.event_id))
            # Clips can arrive out of order (newest first after an outage): only a newer picture
            # replaces the camera's latest still.
            cur = conn.execute(
                "UPDATE cameras SET latest_still_id=?, latest_still_at=?, latest_source='clip' "
                "WHERE id=? AND (latest_still_at IS NULL OR latest_still_at <= ?)",
                (best.id, taken_at, ctx.camera_id, taken_at),
            )
            is_latest = cur.rowcount > 0
        ctx.results[self.name] = {"count": len(stills), "best": best.id, "latest": is_latest}
        if is_latest:
            await asyncio.to_thread(self.media.write_latest, ctx.camera_id, best_path)
            ctx.publish(messages.StillMsg(camera=ctx.camera_id, etag=still_etag(best.id)))
        ctx.publish(messages.EventUpdatedMsg(event=ctx.event_id, change="stills"))

    def _drop_existing(self, event_id: str) -> None:
        """A re-run (or a replaced clip) starts clean.

        Only stills cut from a clip go. A doorbell press that owns its clip (the saved live view, live_record.py)
        keeps the picture it got before the clip existed: a snapshot or a live frame, which has no ``clip_id``.
        """
        for row in self.db.all("SELECT id, rel_path FROM stills WHERE event_id=? AND clip_id IS NOT NULL", (event_id,)):
            try:
                (self.settings.share_dir / row["rel_path"]).unlink()
            except OSError:
                pass
            # A camera whose latest picture was one of these gets its latest from this run.
            self.db.execute("UPDATE cameras SET latest_still_id=NULL, latest_still_at=NULL WHERE latest_still_id=?", (row["id"],))
        self.db.execute("DELETE FROM stills WHERE event_id=? AND clip_id IS NOT NULL", (event_id,))


class Pipeline:
    def __init__(self, settings: Settings, db: Database, bus: EventBus, stages: list[Stage]) -> None:
        self.settings = settings
        self.db = db
        self.bus = bus
        self.stages: list[Stage] = stages  # the order here is the order they run in
        # (-start time, arrival number, clip id): the newest clip comes out first.
        self._queue: asyncio.PriorityQueue[tuple[float, int, int]] = asyncio.PriorityQueue()
        self._arrivals = itertools.count()
        self._busy = 0
        self._idle = asyncio.Event()
        self._idle.set()
        self.processed = 0

    def enqueue(self, clip_id: int) -> None:
        self._idle.clear()
        start = self.db.scalar("SELECT start_utc FROM clips WHERE id=?", (clip_id,))
        self._queue.put_nowait((-float(start or 0.0), next(self._arrivals), clip_id))

    def enqueue_unfinished(self) -> int:
        rows = self.db.all(
            "SELECT id FROM clips WHERE state='complete' AND pipeline='pending' AND duplicate_of IS NULL "
            "AND deleted_at IS NULL ORDER BY start_utc DESC"
        )
        for row in rows:
            self.enqueue(row["id"])
        return len(rows)

    @property
    def queued(self) -> int:
        return self._queue.qsize() + self._busy

    async def drain(self, timeout: float | None = None) -> None:
        """Wait until every queued clip has been through the stages."""
        await asyncio.wait_for(self._idle.wait(), timeout)

    async def run_forever(self) -> None:
        while True:
            _, _, clip_id = await self._queue.get()
            self._busy += 1
            try:
                await self.process(clip_id)
            except asyncio.CancelledError:
                raise
            except Exception:
                log.exception("pipeline: clip %d failed outside a stage", clip_id)
            finally:
                self._busy -= 1
                self.processed += 1
                if self._queue.empty() and self._busy == 0:
                    self._idle.set()

    async def process(self, clip_id: int) -> ClipContext | None:
        row = self.db.one("SELECT * FROM clips WHERE id=?", (clip_id,))
        if row is None or row["state"] != "complete" or row["deleted_at"] is not None or not row["rel_path"] or not row["event_id"]:
            return None
        ctx = ClipContext(
            clip_id=clip_id,
            event_id=row["event_id"],
            camera_id=row["camera_id"],
            clip_path=self.settings.share_dir / row["rel_path"],
            rel_path=row["rel_path"],
            start_utc=row["start_utc"],
            duration_s=row["duration_s"] or 0.0,
        )
        errors: list[str] = []
        try:
            for stage in self.stages:
                try:
                    await stage.run(ctx)
                except asyncio.CancelledError:
                    raise
                except Exception as exc:
                    log.exception("pipeline: stage %s failed for clip %d", stage.name, clip_id)
                    ctx.failed.append(stage.name)
                    errors.append(f"{stage.name}: {exc}")
        finally:
            for msg in ordered_outbox(ctx.outbox):
                self.bus.publish(msg)
        self.db.execute(
            "UPDATE clips SET pipeline=?, pipeline_error=? WHERE id=?",
            ("failed" if errors else "done", "; ".join(errors)[:500] or None, clip_id),
        )
        return ctx
