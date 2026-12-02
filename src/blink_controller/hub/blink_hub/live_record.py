"""The live view that follows a doorbell press, saved as the press's video (FR-LIVE-19 to -22).

Why: with local storage Blink saves no clip of a press while a live view of the doorbell is open (Blink's own
support pages say so), and a display or page set to open the live view at a press opens it within a second. A
press answered that way had no video at all. The hub already relays that live view, so it keeps what it relays.

- **When.** A live view of a camera that opens within ``system.doorbell.clip_window_s`` after a press at that camera
  is recorded from its first picture; a press while a live view of that camera is already open starts recording
  then. One recording per press, one per session; nothing else is ever recorded. Switch:
  ``system.doorbell.record_live``.
- **How.** The recorder is one more consumer of the session's fan-out (never dropped, nothing lost at the end): the
  normalised MPEG-TS goes to ``incoming/live~<camera>~<press>~<start ms>.ts.part`` as it arrives. Nothing is
  re-encoded, and the hub starts no Blink session for it (FR-LIVE-15 stands).
- **Filing.** When the session ends the TS is rewrapped as MP4 (FFmpeg, copy), checked like any clip, and filed as
  ``clips/<camera>/YYYY/MM/DD/<camera>_<date>_<time>_live.mp4``. Its ``clips`` row (volume ``live``) belongs to the
  PRESS's event: the press gets ``clip_id`` and an end time, so every place that shows, plays, exports or deletes an
  event's clip works for it. The clip then runs the ordinary pipeline (stills, detection, rules, doorbell picture).
- **Picture.** A few seconds into the recording one frame is cut and offered as the press's picture
  (``DoorbellShots.offer_live_frame``), so a notification's picture does not wait for the live view to end.
- **After a restart.** The file name carries all that filing needs; ``recover()`` files what a stopped hub left.

Nothing here can hold up the live view: every failure is caught, logged and journaled.
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
import time
from collections import Counter
from datetime import datetime
from pathlib import Path
from typing import TYPE_CHECKING, Any

from . import ffmpeg, tzrule
from .db import dumps, loads
from .ingest import hash_file, move_file

if TYPE_CHECKING:
    from .hub import Hub
    from .live import LiveSession

log = logging.getLogger(__name__)

VOLUME = "live"  # clips.volume of a saved live view (a card's volume is its serial number)
PREFIX = "live~"
TS_SUFFIX = ".ts.part"  # ".part": ingest's sweep removes one nobody finished
MIN_BYTES = 188 * 400  # less than this is no video worth filing
FRAME_AFTER_S = 3.0  # the press's picture is cut once this much has been recorded ...
FRAME_AT_S = 1.5  # ... from this far in (the very first frames are often still adjusting)
PRESS_AHEAD_S = 30.0  # a press may be stamped this far ahead of the hub's clock


def _unlink(path: Path | None) -> None:
    if path is not None:
        with contextlib.suppress(OSError):
            path.unlink()


class Recording:
    """One session's recording: fan-out chunks to a file, in order, as they arrive."""

    def __init__(self, owner: LiveRecordings, session: LiveSession, press_event: str) -> None:
        self.owner = owner
        self.sid, self.camera_id, self.press_event = session.sid, session.camera_id, press_event
        self.fanout = session.fanout
        self.queue = session.fanout.attach(limit=0)
        self.path: Path | None = None
        self.started_at: float | None = None  # wall clock of the first bytes
        self.bytes = 0
        self.error = ""
        self.task = asyncio.get_running_loop().create_task(self._write(), name=f"live-record-{self.camera_id}")

    async def _write(self) -> None:
        loop = asyncio.get_running_loop()
        fh = None
        try:
            while (chunk := await self.queue.get()) is not None:
                if fh is None:
                    self.started_at = time.time()
                    self.path = self.owner.part_path(self.camera_id, self.press_event, self.started_at)
                    # Unbuffered: what was written is in the file, so the press's picture can be cut while it grows.
                    fh = await loop.run_in_executor(None, lambda: open(self.path, "wb", buffering=0))
                    self.owner.early_frame(self)
                await loop.run_in_executor(None, fh.write, chunk)
                self.bytes += len(chunk)
        except OSError as exc:
            self.error = f"{type(exc).__name__}: {exc}"
            log.warning("live: recording %s stopped: %s", self.camera_id, self.error)
        finally:
            self.fanout.detach(self.queue)
            if fh is not None:
                with contextlib.suppress(OSError, ValueError):
                    fh.close()


class LiveRecordings:
    def __init__(self, hub: Hub) -> None:
        self.hub = hub
        self.active: dict[str, Recording] = {}  # by session id
        self.counts: Counter[str] = Counter()

    def cfg(self):
        return self.hub.config.doc.system.doorbell

    def describe(self) -> dict[str, Any]:
        return {"record_live": self.cfg().record_live, "recording": len(self.active), "counts": dict(self.counts)}

    def _spawn(self, coro, name: str) -> None:
        task = asyncio.get_running_loop().create_task(coro, name=name)
        self.hub._side_tasks.add(task)
        task.add_done_callback(self.hub._side_tasks.discard)

    # ---- the press's record -------------------------------------------------------------------------

    def _note(self, event_id: str, **changes: Any) -> None:
        """``data.recording`` on the press: state (recording | saved | empty | failed) and what happened."""
        with self.hub.db.transaction() as conn:
            row = conn.execute("SELECT data FROM events WHERE id=?", (event_id,)).fetchone()
            if row is None:
                return
            data = loads(row["data"], {})
            rec = data.get("recording") or {}
            rec.update(changes)
            data["recording"] = rec
            conn.execute("UPDATE events SET data=? WHERE id=?", (dumps(data), event_id))

    def _journal(self, event_id: str, camera_id: str, text: str, **data: Any) -> None:
        cam = self.hub.config.doc.camera(camera_id)
        try:
            self.hub.events.record_system(
                "doorbell_recording", f"Doorbell press at {cam.name if cam else camera_id}: {text}",
                camera_id=camera_id, data={"event": event_id, **data},
            )
        except Exception:
            log.exception("live: could not journal a recording")

    def _press_for(self, camera_id: str, now: float) -> str | None:
        """The newest press at this camera inside the window that has no video and no recording yet."""
        since = now - float(self.cfg().clip_window_s)
        rows = self.hub.db.all(
            "SELECT id, data FROM events WHERE kind='doorbell' AND source='push' AND camera_id=? AND clip_id IS NULL "
            "AND (ts >= ? OR created_at >= ?) AND ts <= ? ORDER BY ts DESC LIMIT 5",
            (camera_id, since, since, now + PRESS_AHEAD_S),
        )
        for row in rows:
            state = (loads(row["data"], {}).get("recording") or {}).get("state")
            if state not in ("recording", "saved"):
                return row["id"]
        return None

    # ---- start --------------------------------------------------------------------------------------

    def consider(self, session: LiveSession) -> None:
        """Called by LiveManager.open for a new or a joined session. Never raises to the caller's harm, never waits."""
        if session.sid in self.active or not session.alive or not self.cfg().record_live:
            return
        press = self._press_for(session.camera_id, time.time())
        if press is not None:
            self._start(session, press)

    def on_press(self, event_id: str, camera_id: str) -> None:
        """A press while a live view of that camera is already open: record from now."""
        if not self.cfg().record_live:
            return
        for session in self.hub.live.active():
            if session.camera_id == camera_id and session.sid not in self.active:
                self._start(session, event_id)
                return

    def expected(self, camera_id: str) -> bool:
        """Will a live view of this camera be recorded for a press that arrives now?

        Yes while one is open, or while a display set to open the live view at a press is online. The press's
        picture then comes from that live view, and a Blink snapshot must not race the display for the camera.
        """
        doc = self.hub.config.doc
        if not doc.system.doorbell.record_live:
            return False
        if any(s.camera_id == camera_id for s in self.hub.live.active()):
            return True
        return any(
            dev.live.auto_open_doorbell and self.hub.devices.is_online(dev_id) for dev_id, dev in doc.esp_devices.items()
        )

    def _start(self, session: LiveSession, press_event: str) -> None:
        self.active[session.sid] = Recording(self, session, press_event)
        self.counts["started"] += 1
        self._note(press_event, state="recording", sid=session.sid, at=round(time.time(), 1))
        log.info("live: recording %s (%s) for the doorbell press %s", session.camera_id, session.sid, press_event)

    def part_path(self, camera_id: str, press_event: str, started_at: float) -> Path:
        return self.hub.settings.incoming_dir / f"{PREFIX}{camera_id}~{press_event}~{int(started_at * 1000)}{TS_SUFFIX}"

    # ---- the press's picture, early -----------------------------------------------------------------

    def early_frame(self, rec: Recording) -> None:
        self._spawn(self._early_frame(rec), name=f"live-frame-{rec.camera_id}")

    async def _early_frame(self, rec: Recording) -> None:
        hub = self.hub
        tmp = hub.settings.cache_dir / f"live-frame-{rec.sid}.jpg"
        try:
            await asyncio.sleep(FRAME_AFTER_S)
            pic = hub.doorbell.picture(rec.press_event)
            if pic is None or pic.get("state") in ("sent", "off") or rec.path is None or not rec.path.exists():
                return
            width = hub.config.doc.system.detection.stills.target_width
            made = await asyncio.to_thread(ffmpeg.extract_frame_at, hub.settings.ffmpeg, rec.path, tmp, FRAME_AT_S, width)
            if not made:
                made = await asyncio.to_thread(ffmpeg.extract_frame_at, hub.settings.ffmpeg, rec.path, tmp, 0.0, width)
            if not made:
                log.info("live: no frame could be cut from the recording of %s yet", rec.camera_id)
                return
            jpeg = await asyncio.to_thread(tmp.read_bytes)
            if await hub.doorbell.offer_live_frame(rec.press_event, rec.camera_id, jpeg):
                self.counts["frame_used"] += 1
        except asyncio.CancelledError:
            raise
        except Exception:
            log.exception("live: the picture from the recording of %s failed", rec.camera_id)
        finally:
            _unlink(tmp)

    # ---- end and filing -----------------------------------------------------------------------------

    def session_over(self, session: LiveSession) -> None:
        rec = self.active.pop(session.sid, None)
        if rec is not None:
            self._spawn(self._finish(rec), name=f"live-file-{rec.camera_id}")

    async def _finish(self, rec: Recording) -> None:
        try:
            await asyncio.wait_for(rec.task, 60)  # the writer ends at the fan-out's end
        except asyncio.CancelledError:
            raise
        except Exception:
            log.exception("live: the recorder for %s did not end cleanly", rec.camera_id)
        if rec.path is None or rec.started_at is None or rec.bytes < MIN_BYTES:
            _unlink(rec.path)
            self.counts["empty"] += 1
            why = rec.error or "the live view ended before any video arrived"
            self._note(rec.press_event, state="empty", reason=why[:200])
            self._journal(rec.press_event, rec.camera_id, f"the live view was not saved ({why})")
            return
        await self.file(rec.path, rec.camera_id, rec.press_event, rec.started_at)

    async def file(self, ts_path: Path, camera_id: str, press_event: str, started_at: float) -> bool:
        """Rewrap, check and file one recorded TS as the press's clip. True when filed."""
        try:
            return await self._file(ts_path, camera_id, press_event, started_at)
        except asyncio.CancelledError:
            raise  # the hub is stopping: the TS stays, recover() files it at the next start
        except OSError as exc:
            # The share is not writable now. Keep the TS for the next start.
            log.error("live: could not file the recording %s: %s", ts_path.name, exc)
            self._note(press_event, state="failed", reason=f"{type(exc).__name__}: {exc}"[:200])
            return False
        except Exception as exc:
            log.exception("live: filing the recording %s failed", ts_path.name)
            self._note(press_event, state="failed", reason=type(exc).__name__)
            _unlink(ts_path)
            return False

    async def _file(self, ts_path: Path, camera_id: str, press_event: str, started_at: float) -> bool:
        hub = self.hub
        s = hub.settings
        mp4 = ts_path.with_name(ts_path.name[: -len(TS_SUFFIX)] + ".mp4.part")

        def give_up(why: str) -> bool:
            _unlink(mp4)
            _unlink(ts_path)
            self.counts["failed"] += 1
            self._note(press_event, state="failed", reason=why[:200])
            self._journal(press_event, camera_id, f"the live view could not be saved ({why[:120]})")
            return False

        press = hub.db.one("SELECT id, clip_id FROM events WHERE id=?", (press_event,))
        if press is None or press["clip_id"] is not None:
            # The press was deleted, or already has its video (filed twice after a restart).
            _unlink(mp4)
            _unlink(ts_path)
            return False
        made, why = await asyncio.to_thread(ffmpeg.remux_ts, s.ffmpeg, ts_path, mp4)
        if not made:
            return give_up(why or "FFmpeg made no file")
        probe = await asyncio.to_thread(ffmpeg.probe, s.ffprobe, mp4)
        if not probe.ok:
            return give_up(probe.reason)
        crc, sha, size = await asyncio.to_thread(hash_file, mp4)
        local = datetime.fromtimestamp(started_at, tz=tzrule.get_zone(hub.config.doc.system.timezone))

        async with hub.ingest._filing_lock:  # one writer of clip names at a time, with the card's clips
            rel_path = self._destination(camera_id, local)
            await asyncio.to_thread(move_file, mp4, s.share_dir / rel_path)
            now = time.time()
            with hub.db.transaction() as conn:
                cur = conn.execute(
                    "INSERT INTO clips (volume, src_path, size, state, part_name, crc32, sha256, camera_id, layout, start_utc, "
                    "duration_s, codec, width, height, has_audio, rel_path, event_id, pipeline, created_at, completed_at) "
                    "VALUES (?, ?, ?, 'complete', ?, ?, ?, ?, 'live', ?, ?, ?, ?, ?, ?, ?, ?, 'pending', ?, ?)",
                    (VOLUME, rel_path, size, ts_path.name, crc, sha, camera_id, started_at, probe.duration_s, probe.codec,
                     probe.width, probe.height, 1 if probe.has_audio else 0, rel_path, press_event, now, now),
                )
                clip_id = int(cur.lastrowid)
                linked = conn.execute(
                    "UPDATE events SET clip_id=?, end_ts=? WHERE id=? AND clip_id IS NULL",
                    (clip_id, started_at + probe.duration_s, press_event),
                ).rowcount
                if not linked:  # the press went away between the check and now: the clip must not be an orphan
                    conn.execute("UPDATE clips SET state='superseded', rel_path=NULL, event_id=NULL, deleted_at=? WHERE id=?", (now, clip_id))
        if not linked:
            _unlink(s.share_dir / rel_path)
            _unlink(ts_path)
            return False
        _unlink(ts_path)
        self.counts["saved"] += 1
        self._note(press_event, state="saved", clip=clip_id, seconds=round(probe.duration_s, 1), bytes=size)
        self._journal(
            press_event, camera_id, f"saved {probe.duration_s:.0f} s of the live view as its video",
            clip=clip_id, seconds=round(probe.duration_s, 1),
        )
        log.info("live: filed the recording of %s -> %s (%d bytes, %.1f s)", camera_id, rel_path, size, probe.duration_s)
        hub.pipeline.enqueue(clip_id)
        return True

    def _destination(self, camera_id: str, local: datetime) -> str:
        folder = f"clips/{camera_id}/{local:%Y}/{local:%m}/{local:%d}"
        stem = f"{camera_id}_{local:%Y-%m-%d}_{local:%H-%M-%S}_live"
        n = 1
        while True:
            rel_path = f"{folder}/{stem}{'' if n == 1 else f'_{n}'}.mp4"
            claimed = self.hub.db.one("SELECT id FROM clips WHERE rel_path=? LIMIT 1", (rel_path,))
            if claimed is None and not (self.hub.settings.share_dir / rel_path).exists():
                return rel_path
            n += 1

    # ---- after a restart ----------------------------------------------------------------------------

    def recover(self) -> int:
        """File the recordings a stopped hub left in ``incoming/``. Returns how many were found."""
        found = 0
        try:
            entries = sorted(self.hub.settings.incoming_dir.glob(f"{PREFIX}*"))
        except OSError:
            return 0
        for path in entries:
            if not path.name.endswith(TS_SUFFIX):
                _unlink(path)  # a half-made MP4
                continue
            parts = path.name[len(PREFIX): -len(TS_SUFFIX)].split("~")
            try:
                camera_id, press_event, started_at = parts[0], parts[1], int(parts[2]) / 1000
            except (IndexError, ValueError):
                _unlink(path)
                continue
            found += 1
            self._spawn(self.file(path, camera_id, press_event, started_at), name=f"live-file-{camera_id}")
        if found:
            log.info("live: %d recording(s) left by the last run are being filed", found)
        return found
