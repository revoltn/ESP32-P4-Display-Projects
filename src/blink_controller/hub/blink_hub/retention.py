"""Pruning the clip library on the share (technical approach 5.13, FR-HUB-10).

Hourly sweep:

1. By age (rule C30): clips whose event is an alert are kept ``alert_days``, the rest
   ``detection_days``.
2. By size (rule C31): when clips and stills together exceed 95 % of ``share_cap_gb``, the oldest
   are deleted until the library is at 90 %.

Pinned events are never deleted, and the size rule never touches the last 24 hours. Stills, the
thumbnail, the detector's labels and the alert records follow their event. The clip's ledger row stays, marked deleted, so the display is not
asked to upload the clip again while it is still on the card.
"""

from __future__ import annotations

import asyncio
import logging
import os
import time
from pathlib import Path
from typing import Any

from . import audit, messages
from .config import ConfigStore
from .db import Database
from .events import EventBus, EventStore
from .ingest import IngestService
from .media import MediaService
from .settings import Settings

log = logging.getLogger(__name__)

KEEP_RECENT_S = 24 * 3600
HIGH_WATER = 0.95
LOW_WATER = 0.90
SYSTEM_EVENT_DAYS = 90


class RetentionService:
    def __init__(self, settings: Settings, db: Database, config: ConfigStore, events: EventStore, bus: EventBus,
                 media: MediaService, ingest: IngestService) -> None:
        self.settings, self.db, self.config, self.events, self.bus = settings, db, config, events, bus
        self.media, self.ingest = media, ingest
        self.last_sweep: dict[str, Any] | None = None

    # ---- figures ------------------------------------------------------------------------------------

    def library_bytes(self) -> int:
        clips = self.db.scalar(
            "SELECT COALESCE(SUM(size), 0) FROM clips WHERE state='complete' AND deleted_at IS NULL AND duplicate_of IS NULL"
        )
        stills = self.db.scalar("SELECT COALESCE(SUM(bytes), 0) FROM stills")
        return int(clips) + int(stills)

    def clip_count(self) -> int:
        return int(self.db.scalar(
            "SELECT COUNT(*) FROM clips WHERE state='complete' AND deleted_at IS NULL AND duplicate_of IS NULL"
        ))

    # ---- deleting -----------------------------------------------------------------------------------

    def delete_event(self, event_id: str) -> int:
        """Remove an event with its clip, stills and thumbnail. Returns the bytes freed."""
        row = self.db.one("SELECT * FROM events WHERE id=?", (event_id,))
        if row is None:
            return 0
        share = self.settings.share_dir
        freed = 0
        touched: set[Path] = set()

        latest = {r["latest_still_id"] for r in self.db.all("SELECT latest_still_id FROM cameras WHERE latest_still_id IS NOT NULL")}
        for still in self.db.all("SELECT * FROM stills WHERE event_id=?", (event_id,)):
            if still["id"] in latest:
                # A camera with no newer motion keeps showing this picture: detach it instead.
                self.db.execute("UPDATE stills SET event_id=NULL, clip_id=NULL WHERE id=?", (still["id"],))
                continue
            path = share / still["rel_path"]
            freed += _unlink(path)
            touched.add(path.parent)
            self.db.execute("DELETE FROM stills WHERE id=?", (still["id"],))

        _unlink(self.media.thumb_path(event_id))

        if row["clip_id"] is not None:
            clip = self.db.one("SELECT * FROM clips WHERE id=?", (row["clip_id"],))
            if clip is not None and clip["rel_path"] and clip["deleted_at"] is None:
                path = share / clip["rel_path"]
                freed += _unlink(path)
                touched.add(path.parent)
            now = time.time()
            # The row stays as a tombstone; copies of the same bytes are tombstoned with it.
            self.db.execute(
                "UPDATE clips SET deleted_at=?, rel_path=NULL, event_id=NULL WHERE id=? OR duplicate_of=?",
                (now, row["clip_id"], row["clip_id"]),
            )

        self.db.execute("DELETE FROM event_labels WHERE event_id=?", (event_id,))
        self.db.execute("DELETE FROM alerts WHERE event_id=?", (event_id,))
        self.db.execute("DELETE FROM events WHERE id=?", (event_id,))
        for folder in touched:
            self._prune_empty(folder)
        self.bus.publish(messages.EventUpdatedMsg(event=event_id, change="deleted"))
        return freed

    def _prune_empty(self, folder: Path) -> None:
        """Remove empty DD, MM and YYYY folders. Never the camera folder or anything above it."""
        for root in (self.settings.clips_dir, self.settings.stills_dir):
            try:
                rel = folder.relative_to(root)
            except ValueError:
                continue
            parts = rel.parts  # <camera>/YYYY/MM/DD
            for depth in range(len(parts), 1, -1):
                try:
                    os.rmdir(root.joinpath(*parts[:depth]))
                except OSError:
                    return

    # ---- the sweep ----------------------------------------------------------------------------------

    def sweep(self, now: float | None = None) -> dict[str, Any]:
        now = time.time() if now is None else now
        cfg = self.config.doc.system.retention
        report: dict[str, Any] = {"at": now, "by_age": 0, "by_size": 0, "freed_bytes": 0}

        # 1. Age, per severity.
        for clause, days in (("severity = 'alert'", cfg.alert_days), ("COALESCE(severity, '') <> 'alert'", cfg.detection_days)):
            cutoff = now - days * 86400
            rows = self.db.all(
                f"SELECT id FROM events WHERE kind <> 'system' AND pinned = 0 AND ts < ? AND {clause} ORDER BY ts", (cutoff,)
            )
            for row in rows:
                report["freed_bytes"] += self.delete_event(row["id"])
                report["by_age"] += 1

        # 2. Size cap: from 95 % down to 90 %, oldest first, sparing pinned and the last 24 hours.
        cap = int(cfg.share_cap_gb * 1024**3)
        size = self.library_bytes()
        if size > cap * HIGH_WATER:
            target = cap * LOW_WATER
            rows = self.db.all(
                "SELECT id FROM events WHERE kind <> 'system' AND pinned = 0 AND ts < ? ORDER BY ts", (now - KEEP_RECENT_S,)
            )
            for row in rows:
                if size <= target:
                    break
                freed = self.delete_event(row["id"])
                size -= freed
                report["freed_bytes"] += freed
                report["by_size"] += 1
            if size > target:
                self.events.record_system(
                    "share_over_cap",
                    "The clip library is above its size cap and nothing more may be deleted (pinned or recent clips)",
                    data={"library_bytes": size, "cap_bytes": cap},
                )

        # 3. Housekeeping.
        latest = "SELECT latest_still_id FROM cameras WHERE latest_still_id IS NOT NULL"
        for still in self.db.all(f"SELECT id, rel_path FROM stills WHERE event_id IS NULL AND source IN ('clip', 'snapshot') AND id NOT IN ({latest})"):
            path = self.settings.share_dir / still["rel_path"]
            report["freed_bytes"] += _unlink(path)
            self.db.execute("DELETE FROM stills WHERE id=?", (still["id"],))
            self._prune_empty(path.parent)
        self.db.execute("DELETE FROM events WHERE kind='system' AND ts < ?", (now - SYSTEM_EVENT_DAYS * 86400,))
        audit.prune(self.db, now)  # audit rows: audit.KEEP_DAYS (180)
        report["stale_parts"] = self.ingest.sweep_incoming()
        report["cache_files"] = self.media.sweep_cache()
        report["library_bytes"] = self.library_bytes()

        if report["by_age"] or report["by_size"]:
            self.events.record_system(
                "retention",
                f"Retention removed {report['by_age']} clips by age and {report['by_size']} by size "
                f"({report['freed_bytes'] / 1e6:.1f} MB)",
                data=report,
            )
        self.last_sweep = report
        return report

    async def run_forever(self) -> None:
        await asyncio.sleep(min(60.0, self.settings.retention_interval_s))
        while True:
            try:
                await asyncio.to_thread(self.sweep)
            except asyncio.CancelledError:
                raise
            except Exception:
                log.exception("retention: sweep failed")
            await asyncio.sleep(self.settings.retention_interval_s)


def _unlink(path: Path) -> int:
    try:
        size = path.stat().st_size
        path.unlink()
        return size
    except OSError:
        return 0
