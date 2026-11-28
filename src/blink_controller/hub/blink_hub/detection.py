"""The detection stage: label what moved in a clip (N1 design 1.2, FR-DET-01..04).

The pure rules are in ``detect.py`` and the model runs in ``detect_worker.py``. This stage is the glue:

1. the poison guard: ``analysis.state = "running"`` is written before the detector is asked, so a clip
   found in that state at the next start (the hub died during the call) is skipped as ``crashed``
   and never retried in a loop;
2. one ffmpeg run samples the frames, the detector sees them one at a time under a wall budget;
3. the labels go to ``event_labels``, the whole analysis to ``events.data.analysis``;
4. the best frame is cut again at the normal still width and becomes the event's ``best`` still, its
   thumbnail and, when this event held it, the camera's latest still.

Without a model or without OpenCV the stage records ``analysis = {"skipped": "no_model"}`` (or
``no_opencv``, ``bad_model``) and one ``detector_unavailable`` system event per start; rules that need
labels then do not fire.
"""

from __future__ import annotations

import asyncio
import logging
import shutil
import tempfile
import time
from pathlib import Path

from PIL import Image

from . import detect, ffmpeg, ids, messages
from .config import ConfigStore
from .db import Database
from .detect_worker import Detector, DetectorError, DetectorUnavailable
from .events import EventStore
from .media import MediaService, still_etag
from .pipeline import ClipContext
from .settings import Settings

log = logging.getLogger(__name__)

SAMPLE_WIDTH = 640

_UNAVAILABLE_TEXT = {
    "no_model": "The object detector's model file is missing, so clips are not labelled and alert rules that need a label do not fire",
    "bad_model": "The object detector's model file is damaged, so clips are not labelled and alert rules that need a label do not fire",
    "no_opencv": "OpenCV is missing, so clips are not labelled and alert rules that need a label do not fire",
}


class DetectionStage:
    name = "detection"

    def __init__(self, settings: Settings, db: Database, config: ConfigStore, media: MediaService, events: EventStore, detector: Detector) -> None:
        self.settings, self.db, self.config, self.media, self.events, self.detector = settings, db, config, media, events, detector
        self.noted: str | None = None  # the unavailable reason already reported since this start
        self.skipped = 0
        self.analysed = 0

    def describe(self) -> dict:
        return {**self.detector.describe(), "analysed": self.analysed, "skipped": self.skipped, "reported": self.noted}

    async def run(self, ctx: ClipContext) -> None:
        cfg = self.config.doc.system.detection.objects
        if not cfg.enabled:
            return
        prior = self.events.get_analysis(ctx.event_id)
        if prior is not None and prior.get("state") == "running":
            log.warning("detection: clip %d was being analysed when the hub stopped; skipping it", ctx.clip_id)
            self._skip(ctx, "crashed")
            return
        reason = await self.detector.available()
        if reason:
            self._unavailable(ctx, reason)
            return

        plan = detect.frame_plan(ctx.duration_s, cfg.max_frames)
        if not self.events.set_analysis(ctx.event_id, {"state": "running", "at": int(time.time())}, {}):
            return  # the event was deleted
        started = time.monotonic()
        work = Path(tempfile.mkdtemp(prefix="detect-", dir=self.media._tmp_dir()))
        try:
            files = await asyncio.to_thread(
                ffmpeg.extract_sampled, self.settings.ffmpeg, ctx.clip_path, work, SAMPLE_WIDTH, ctx.duration_s, len(plan), cfg.budget_s,
            )
            if not files:
                self.events.set_analysis(ctx.event_id, {"error": "no_frames"}, {})
                raise RuntimeError("no frame could be decoded for detection")
            frames: list[detect.Frame] = []
            partial = False
            try:
                for index, path in enumerate(files[: len(plan)]):
                    if time.monotonic() - started > cfg.budget_s:
                        partial = True
                        break
                    frames.append(detect.Frame(plan[index], await self.detector.detect(path)))
            except DetectorUnavailable as exc:
                self._unavailable(ctx, exc.reason)
                return
            except DetectorError as exc:
                self.events.set_analysis(ctx.event_id, {"error": exc.reason, "frames_done": len(frames)}, {})
                ctx.results[self.name] = {"error": exc.reason}
                ctx.publish(messages.EventUpdatedMsg(event=ctx.event_id, change="analysis"))
                raise
            if len(files) < len(plan):
                partial = True
            zones = [z for z in self.config.doc.system.zones if z.camera_id == ctx.camera_id]
            outcome = detect.aggregate(frames, cfg, zones)
            analysis = detect.analysis_dict(
                frames, outcome, detector=self.detector.name, partial=partial, planned=len(plan),
                elapsed_ms=int((time.monotonic() - started) * 1000),
            )
            if not self.events.set_analysis(ctx.event_id, analysis, outcome.labels):
                return
            self.analysed += 1
            ctx.results[self.name] = {"labels": sorted(outcome.labels), "partial": partial}
            ctx.publish(messages.EventUpdatedMsg(event=ctx.event_id, change="analysis"))
            if outcome.best is not None:
                await self._best_still(ctx, frames[outcome.best[0]].t_s, outcome.best[1].score)
        finally:
            shutil.rmtree(work, ignore_errors=True)

    # ---- unavailable ------------------------------------------------------------------------------

    def _skip(self, ctx: ClipContext, reason: str) -> None:
        self.skipped += 1
        self.events.set_analysis(ctx.event_id, {"skipped": reason}, {})
        ctx.results[self.name] = {"skipped": reason}
        ctx.publish(messages.EventUpdatedMsg(event=ctx.event_id, change="analysis"))

    def _unavailable(self, ctx: ClipContext, reason: str) -> None:
        self._skip(ctx, reason)
        if self.noted != reason:
            self.noted = reason
            self.events.record_system("detector_unavailable", _UNAVAILABLE_TEXT.get(reason, f"The object detector is unavailable ({reason})"), data={"reason": reason})

    # ---- the best frame ---------------------------------------------------------------------------

    async def _best_still(self, ctx: ClipContext, t_s: float, score: float) -> None:
        stem = Path(ctx.rel_path).stem
        day_rel = "/".join(Path(ctx.rel_path).parent.as_posix().split("/")[1:])
        dest = self.settings.stills_dir / day_rel / f"{stem}_det.jpg"
        width = self.config.doc.system.detection.stills.target_width
        if not await asyncio.to_thread(ffmpeg.extract_frame_at, self.settings.ffmpeg, ctx.clip_path, dest, t_s, width):
            log.warning("detection: could not cut the best frame of clip %d", ctx.clip_id)
            return
        try:
            with Image.open(dest) as im:
                w, h = im.size
        except OSError:
            dest.unlink(missing_ok=True)
            return
        still_id = ids.still_id()
        old_best = (ctx.results.get("stills") or {}).get("best")
        now = time.time()
        taken_at = ctx.start_utc + t_s
        with self.db.transaction() as conn:
            if conn.execute("SELECT 1 FROM events WHERE id=?", (ctx.event_id,)).fetchone() is None:
                dest.unlink(missing_ok=True)
                return
            conn.execute("UPDATE stills SET role='extra' WHERE event_id=? AND role='best'", (ctx.event_id,))
            conn.execute(
                "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, score, rel_path, "
                "width, height, bytes, created_at) VALUES (?, ?, ?, ?, 'clip', 'best', ?, ?, ?, ?, ?, ?, ?, ?)",
                (still_id, ctx.camera_id, ctx.event_id, ctx.clip_id, t_s, taken_at, score,
                 dest.relative_to(self.settings.share_dir).as_posix(), w, h, dest.stat().st_size, now),
            )
            conn.execute("UPDATE events SET thumb=1 WHERE id=?", (ctx.event_id,))
            cur = conn.execute(
                "UPDATE cameras SET latest_still_id=?, latest_still_at=? WHERE id=? AND latest_still_id=?",
                (still_id, taken_at, ctx.camera_id, old_best or ""),
            )
            held_latest = cur.rowcount > 0
        await asyncio.to_thread(self.media.write_thumb, ctx.event_id, dest)
        if held_latest:
            await asyncio.to_thread(self.media.write_latest, ctx.camera_id, dest)
            ctx.publish(messages.StillMsg(camera=ctx.camera_id, etag=still_etag(still_id)))
        ctx.results[self.name]["best_still"] = still_id
        ctx.publish(messages.EventUpdatedMsg(event=ctx.event_id, change="stills"))
