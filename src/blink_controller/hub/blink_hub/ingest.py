"""Clip ingest: query, resumable upload, checks, filing (technical approach 5.3).

The promise (FR-CLIP-04): after any interruption (a dropped connection, a display reset, a hub
restart, a power cut) the share holds exactly one complete copy of each clip.

How it is kept:

- A clip's identity is ``(volume serial, path on the card, size)``; the ``clips`` table is the
  ledger the display asks about.
- Bytes are appended to ``incoming/<hash>.part``. The part file's length IS the upload offset, so
  there is no separate counter to get out of step.
- When the last byte is in: length, CRC32 over the whole file, then ffprobe. A failure deletes the
  part and answers 422; the display sends the clip again (FR-CLIP-09).
- Filing is a three-step write-ahead: (1) commit a "filing" intent naming the destination,
  (2) rename the part to the destination, (3) commit "complete" together with the event. A crash
  between any two steps is finished or undone by ``recover()`` at the next start.
- A clip whose bytes are already held (same SHA-256) is recorded as held without a second file.
"""

from __future__ import annotations

import asyncio
import errno
import hashlib
import logging
import os
import re
import shutil
import time
import zlib
from dataclasses import dataclass, field
from datetime import timezone
from pathlib import Path
from typing import Any, AsyncIterator, Callable

from starlette.requests import ClientDisconnect

from . import ffmpeg, sm2, tzrule
from .config import ConfigStore
from .db import Database
from .events import EventStore
from .settings import Settings

log = logging.getLogger(__name__)

MAX_QUERY_BATCH = 500
REJECTS_BEFORE_FINAL = 3
READ_IDLE_TIMEOUT_S = 60.0
VOLUME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$")
CRC_RE = re.compile(r"^[0-9a-fA-F]{8}$")


@dataclass
class PutResult:
    status: int
    body: dict[str, Any]
    headers: dict[str, str] = field(default_factory=dict)


@dataclass
class ClipState:
    offset: int
    length: int
    complete: bool


@dataclass(eq=False)
class _Slot:
    """Serialises uploads of one clip; lets a newer request take over from a stalled one."""

    lock: asyncio.Lock = field(default_factory=asyncio.Lock)
    superseded: asyncio.Event | None = None  # set to stop the request that is reading a body
    users: int = 0


def part_name(volume: str, path: str, size: int) -> str:
    digest = hashlib.sha256(f"{volume}\n{path}\n{size}".encode("utf-8")).hexdigest()
    return f"{digest[:32]}.part"


def hash_file(path: Path) -> tuple[str, str, int]:
    """(crc32 as 8 hex digits, sha256, length). CRC-32 is the zlib / IEEE 802.3 one."""
    crc, sha, length = 0, hashlib.sha256(), 0
    with open(path, "rb") as fh:
        while chunk := fh.read(1 << 20):
            crc = zlib.crc32(chunk, crc)
            sha.update(chunk)
            length += len(chunk)
    return f"{crc & 0xFFFFFFFF:08x}", sha.hexdigest(), length


def move_file(src: Path, dest: Path) -> None:
    """Rename; if the two folders are on different filesystems, copy, flush and rename."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    for attempt in range(8):
        try:
            os.replace(src, dest)
            return
        except PermissionError:
            # Windows only: the file being replaced is open (a viewer, ffmpeg). Give it a moment.
            if attempt == 7:
                raise
            time.sleep(0.25)
        except OSError as exc:
            if exc.errno != errno.EXDEV:
                raise
            break
    tmp = dest.with_name(f".{dest.name}.tmp")
    with open(src, "rb") as fin, open(tmp, "wb") as fout:
        shutil.copyfileobj(fin, fout, 1 << 20)
        fout.flush()
        os.fsync(fout.fileno())
    os.replace(tmp, dest)
    src.unlink()


class IngestService:
    def __init__(
        self,
        settings: Settings,
        db: Database,
        config: ConfigStore,
        events: EventStore,
        on_filed: Callable[[int], None],
    ) -> None:
        self.settings = settings
        self.db = db
        self.config = config
        self.events = events
        self._on_filed = on_filed  # hands a filed clip to the post-ingest pipeline
        self._slots: dict[tuple[str, str, int], _Slot] = {}
        self._filing_lock = asyncio.Lock()
        self._future_warned_at = -1e9  # monotonic time of the last clip_time_in_future event
        self._finalising: set[asyncio.Task] = set()

    # ---- start-up and shutdown --------------------------------------------------------------------

    def recover(self) -> dict[str, int]:
        """Finish or undo filings that a crash interrupted. Runs before the listeners open."""
        self.settings.incoming_dir.mkdir(parents=True, exist_ok=True)
        counts = {"completed": 0, "moved": 0, "reset": 0}
        for row in self.db.all("SELECT * FROM clips WHERE state='filing'"):
            dest = self.settings.share_dir / row["rel_path"] if row["rel_path"] else None
            part = self.settings.incoming_dir / row["part_name"]
            if dest is not None and _size(dest) == row["size"] and not part.exists():
                self._complete(row["id"])
                counts["completed"] += 1
            elif dest is not None and _size(part) == row["size"]:
                move_file(part, dest)
                self._complete(row["id"])
                counts["moved"] += 1
            else:
                self.db.execute("UPDATE clips SET state='partial', rel_path=NULL WHERE id=?", (row["id"],))
                counts["reset"] += 1
        if any(counts.values()):
            log.warning("ingest: recovered interrupted filings: %s", counts)
        return counts

    async def stop(self) -> None:
        if self._finalising:
            await asyncio.gather(*self._finalising, return_exceptions=True)

    # ---- query --------------------------------------------------------------------------------------

    def query(self, volume: str, clips: list[tuple[str, int]]) -> dict[str, Any]:
        """Which of these does the hub still need? Anything not listed in the answer is held."""
        missing: list[str] = []
        partial: list[dict[str, Any]] = []
        rejected: list[dict[str, str]] = []
        for path, size in clips:
            try:
                norm = sm2.normalise(path)
            except sm2.PathRejected as exc:
                rejected.append({"path": path, "reason": exc.reason})
                continue
            row = self._row(volume, norm, size)
            if row is None:
                reason = self._refusal(norm)
                if reason:
                    rejected.append({"path": path, "reason": reason})
                else:
                    missing.append(path)
            elif row["state"] == "partial":
                offset = self._part_offset(row)
                if offset > 0:
                    partial.append({"path": path, "offset": offset})
                else:
                    missing.append(path)
            elif row["state"] == "rejected":
                rejected.append({"path": path, "reason": row["reject_reason"] or "rejected"})
            # filing, complete, superseded: held
        return {"missing": missing, "partial": partial, "rejected": rejected}

    def state(self, volume: str, path: str, size: int | None) -> ClipState | None:
        """For ``HEAD /clips/{path}``. None = never seen."""
        try:
            norm = sm2.normalise(path)
        except sm2.PathRejected:
            return None
        if size is not None:
            row = self._row(volume, norm, size)
        else:
            row = self.db.one(
                "SELECT * FROM clips WHERE volume=? AND src_path=? ORDER BY id DESC LIMIT 1", (volume, norm)
            )
        if row is None:
            return None
        if row["state"] in ("complete", "filing", "superseded"):
            return ClipState(offset=row["size"], length=row["size"], complete=True)
        if row["state"] == "rejected":
            return None
        return ClipState(offset=self._part_offset(row), length=row["size"], complete=False)

    # ---- upload -------------------------------------------------------------------------------------

    async def receive(
        self,
        *,
        device_id: str,
        volume: str,
        path: str,
        size: int,
        crc32: str,
        offset: int,
        stream: AsyncIterator[bytes],
    ) -> PutResult:
        """``PUT /clips/{path}?offset=N``: the body is bytes N to the end of the clip."""
        if not VOLUME_RE.match(volume or ""):
            return PutResult(400, {"error": "bad_volume", "detail": "X-Volume is missing or malformed"})
        if not CRC_RE.match(crc32 or ""):
            return PutResult(400, {"error": "bad_crc", "detail": "X-Clip-Crc32 must be 8 hex digits"})
        if size <= 0 or offset < 0 or offset > size:
            return PutResult(400, {"error": "bad_length", "detail": "Upload-Length or offset out of range"})
        if size > self.settings.max_clip_mb * 1024 * 1024:
            return PutResult(413, {"error": "too_large", "detail": f"clips above {self.settings.max_clip_mb} MB are refused"})
        try:
            norm = sm2.normalise(path)
            parsed = self._parse(norm)
        except sm2.PathRejected as exc:
            return PutResult(400, {"error": "bad_path", "reason": exc.reason, "detail": str(exc)})
        refusal = self._refusal(norm)
        if refusal:
            return PutResult(400, {"error": "bad_path", "reason": refusal})
        self._check_future(parsed)

        key = (volume, norm, size)
        slot = self._slots.setdefault(key, _Slot())
        slot.users += 1
        handed_over = False
        try:
            if slot.superseded is not None:
                # An earlier request for this clip is still waiting for bytes (its connection may
                # be dead without the hub knowing). The newer request wins.
                slot.superseded.set()
            await slot.lock.acquire()
            try:
                result = await self._receive_locked(slot, device_id, volume, norm, size, crc32.lower(), offset, parsed, stream)
            except BaseException:
                slot.lock.release()
                raise
            if isinstance(result, PutResult):
                slot.lock.release()
                return result
            # Every byte is here. The checks and the filing run in their own task, which now owns
            # the clip's lock: they finish even if this request is cancelled, and no second
            # request can start on the same clip meanwhile.
            task = asyncio.ensure_future(self._finalise_owned(slot, key, result, crc32.lower(), parsed))
            handed_over = True
            self._finalising.add(task)
            task.add_done_callback(self._finalising.discard)
            return await asyncio.shield(task)
        finally:
            if not handed_over:
                self._release_slot(key, slot)

    def _release_slot(self, key: tuple[str, str, int], slot: _Slot) -> None:
        slot.users -= 1
        if slot.users == 0 and self._slots.get(key) is slot:
            del self._slots[key]

    async def _finalise_owned(self, slot: _Slot, key: tuple[str, str, int], clip_id: int, crc32: str, parsed: sm2.ClipPath) -> PutResult:
        try:
            row = self.db.one("SELECT part_name FROM clips WHERE id=?", (clip_id,))
            return await self._finalise(clip_id, self.settings.incoming_dir / row["part_name"], crc32, parsed)
        except Exception:
            log.exception("ingest: filing clip %d failed", clip_id)
            return PutResult(500, {"error": "internal", "detail": "filing failed; the clip is kept and can be sent again"})
        finally:
            slot.lock.release()
            self._release_slot(key, slot)

    async def _receive_locked(
        self, slot: _Slot, device_id: str, volume: str, path: str, size: int, crc32: str, offset: int,
        parsed: sm2.ClipPath, stream: AsyncIterator[bytes],
    ) -> "PutResult | int":
        """Returns the answer, or the clip's row id when every byte has arrived."""
        row = self._row(volume, path, size)
        # "filing" is a committed intent: recover() completes it, so the clip counts as held.
        if row is not None and row["state"] in ("complete", "superseded", "filing"):
            return PutResult(200, {"status": "held", "event": row["event_id"]}, {"Upload-Offset": str(size)})
        if row is not None and row["state"] == "rejected":
            return PutResult(422, {"error": row["reject_reason"] or "rejected", "final": True, "attempts": row["reject_count"]})

        if row is None:
            free = shutil.disk_usage(self.settings.share_dir).free
            if free < size + self.settings.min_share_free_mb * 1024 * 1024:
                return PutResult(507, {"error": "share_full", "detail": "not enough free space on the share"})
            self.db.execute(
                "INSERT INTO clips (volume, src_path, size, state, part_name, device_id, camera_raw, layout, seq, start_utc, created_at) "
                "VALUES (?, ?, ?, 'partial', ?, ?, ?, ?, ?, ?, ?)",
                (volume, path, size, part_name(volume, path, size), device_id, parsed.camera_raw, parsed.layout,
                 parsed.seq, parsed.start_utc.timestamp(), time.time()),
            )
            row = self._row(volume, path, size)
        assert row is not None

        part = self.settings.incoming_dir / row["part_name"]
        part.parent.mkdir(parents=True, exist_ok=True)
        current = _size(part) or 0
        if current > size:  # cannot happen through this code; do not trust it
            part.unlink()
            current = 0
        if offset != current:
            return PutResult(409, {"error": "offset_mismatch", "offset": current}, {"Upload-Offset": str(current)})

        outcome, received = await self._append(slot, part, size - current, stream)
        if outcome == "overflow":
            with open(part, "ab") as fh:
                fh.truncate(current)
            return PutResult(400, {"error": "body_too_long", "offset": current}, {"Upload-Offset": str(current)})
        new_offset = current + received
        if outcome != "ok":
            # The connection went away, stalled, or a newer request took over. Whatever arrived
            # stays in the part file; the answer (if anyone still hears it) says where to resume.
            log.info("ingest: %s interrupted (%s) at %d/%d", path, outcome, new_offset, size)
            return PutResult(409 if outcome == "superseded" else 408, {"error": outcome, "offset": new_offset}, {"Upload-Offset": str(new_offset)})
        if new_offset < size:
            return PutResult(202, {"status": "partial", "offset": new_offset}, {"Upload-Offset": str(new_offset)})

        return row["id"]

    async def _append(self, slot: _Slot, part: Path, room: int, stream: AsyncIterator[bytes]) -> tuple[str, int]:
        """Append the request body to the part file. Returns (ok|disconnected|stalled|superseded|overflow, bytes written).

        Writes happen on the event loop between awaits, so the file never holds half a chunk when
        another request takes over.
        """
        slot.superseded = asyncio.Event()
        superseded = asyncio.ensure_future(slot.superseded.wait())
        received = 0
        outcome = "ok"
        iterator = stream.__aiter__()
        fh = open(part, "ab")
        try:
            while True:
                nxt = asyncio.ensure_future(iterator.__anext__())
                done, _ = await asyncio.wait({nxt, superseded}, timeout=READ_IDLE_TIMEOUT_S, return_when=asyncio.FIRST_COMPLETED)
                if nxt not in done:
                    nxt.cancel()
                    await asyncio.gather(nxt, return_exceptions=True)
                    outcome = "superseded" if superseded in done else "stalled"
                    break
                try:
                    chunk = nxt.result()
                except StopAsyncIteration:
                    break
                except ClientDisconnect:
                    outcome = "disconnected"
                    break
                if not chunk:
                    continue
                if received + len(chunk) > room:
                    outcome = "overflow"
                    break
                fh.write(chunk)
                received += len(chunk)
        finally:
            superseded.cancel()
            slot.superseded = None
            try:
                fh.flush()
                os.fsync(fh.fileno())
            finally:
                fh.close()
        return outcome, received

    # ---- checks and filing --------------------------------------------------------------------------

    async def _finalise(self, clip_id: int, part: Path, crc_claimed: str, parsed: sm2.ClipPath) -> PutResult:
        row = self.db.one("SELECT * FROM clips WHERE id=?", (clip_id,))
        assert row is not None
        size = row["size"]

        crc, sha, length = await asyncio.to_thread(hash_file, part)
        if length != size:
            return self._reject(row, part, "length_mismatch", crc, f"{length} bytes on disk, {size} expected")
        if crc != crc_claimed:
            return self._reject(row, part, "crc_mismatch", crc, f"computed {crc}, display sent {crc_claimed}")
        try:
            probe = await asyncio.to_thread(ffmpeg.probe, self.settings.ffprobe, part)
        except RuntimeError as exc:
            # The hub cannot check clips right now. Keep the bytes; the display retries later.
            log.error("ingest: %s", exc)
            return PutResult(503, {"error": "checker_unavailable", "offset": size}, {"Upload-Offset": str(size), "Retry-After": "60"})
        if not probe.ok:
            return self._reject(row, part, "not_playable", crc, probe.reason)

        # The same bytes already filed under another key (card copied, volume re-created)?
        twin = self.db.one(
            "SELECT * FROM clips WHERE sha256=? AND size=? AND id<>? AND state='complete' AND duplicate_of IS NULL "
            "ORDER BY id LIMIT 1",
            (sha, size, clip_id),
        )
        if twin is not None:
            self.db.execute(
                "UPDATE clips SET state='complete', crc32=?, sha256=?, duplicate_of=?, camera_id=?, rel_path=?, event_id=?, "
                "completed_at=?, pipeline='done' WHERE id=?",
                (crc, sha, twin["id"], twin["camera_id"], twin["rel_path"], twin["event_id"], time.time(), clip_id),
            )
            _unlink(part)
            log.info("ingest: %s is a copy of clip %d; not filed twice", row["src_path"], twin["id"])
            return PutResult(200, {"status": "held", "duplicate": True, "event": twin["event_id"]}, {"Upload-Offset": str(size)})

        camera = self.config.camera_for_clip(parsed.camera_raw)
        zone = tzrule.get_zone(self.config.doc.system.timezone)
        local = parsed.start_utc.astimezone(zone)

        async with self._filing_lock:
            rel_path, already_there = await self._choose_destination(row, camera.id, local, sha)
            dest = self.settings.share_dir / rel_path
            # Step 1: the intent. From here a crash is repaired by recover().
            self.db.execute(
                "UPDATE clips SET state='filing', rel_path=?, crc32=?, sha256=?, camera_id=?, duration_s=?, codec=?, "
                "width=?, height=?, has_audio=? WHERE id=?",
                (rel_path, crc, sha, camera.id, probe.duration_s, probe.codec, probe.width, probe.height,
                 1 if probe.has_audio else 0, clip_id),
            )
            # Step 2: the file appears under its final name in one rename.
            if already_there:
                _unlink(part)
            else:
                try:
                    await asyncio.to_thread(move_file, part, dest)
                except OSError as exc:
                    # Nothing was filed. Withdraw the intent and keep the bytes for the next try.
                    log.error("ingest: cannot move %s to %s: %s", part.name, rel_path, exc)
                    self.db.execute("UPDATE clips SET state='partial', rel_path=NULL WHERE id=?", (clip_id,))
                    return PutResult(503, {"error": "share_unavailable", "offset": size}, {"Upload-Offset": str(size), "Retry-After": "60"})
            # Step 3: complete, with the event.
            event_id, created = self._complete(clip_id)

        self.events.announce(event_id)
        self._on_filed(clip_id)
        log.info("ingest: filed %s -> %s (%d bytes, %.1f s)", row["src_path"], rel_path, size, probe.duration_s)
        return PutResult(
            201 if created else 200,
            {"status": "created" if created else "replaced", "event": event_id, "camera": camera.id, "path": rel_path},
            {"Upload-Offset": str(size)},
        )

    async def _choose_destination(self, row, camera_id: str, local, sha: str) -> tuple[str, bool]:
        """``clips/<camera>/YYYY/MM/DD/<camera>_YYYY-MM-DD_HH-MM-SS[_n].mp4`` in the configured zone.

        Returns (path under the share, True when that file is already there with these very bytes).
        """
        # The same file on the card, uploaded earlier at another size: replace it in place.
        earlier = self.db.one(
            "SELECT rel_path FROM clips WHERE volume=? AND src_path=? AND id<>? AND state='complete' "
            "AND deleted_at IS NULL AND duplicate_of IS NULL AND rel_path IS NOT NULL ORDER BY id DESC LIMIT 1",
            (row["volume"], row["src_path"], row["id"]),
        )
        if earlier is not None:
            return earlier["rel_path"], False

        folder = f"clips/{camera_id}/{local:%Y}/{local:%m}/{local:%d}"
        stem = f"{camera_id}_{local:%Y-%m-%d}_{local:%H-%M-%S}"
        # The suffix starts at the Sync Module's own sequence number (layout A: _002 -> "_2"), so
        # two clips from the same second get the same names whatever order they arrive in.
        n = 1
        if row["layout"] == "A" and (row["seq"] or "").isdigit():
            n = max(1, min(int(row["seq"]), 999))
        while True:
            rel_path = f"{folder}/{stem}{'' if n == 1 else f'_{n}'}.mp4"
            claimed = self.db.one("SELECT id FROM clips WHERE rel_path=? AND id<>? LIMIT 1", (rel_path, row["id"]))
            dest = self.settings.share_dir / rel_path
            if claimed is None:
                if not dest.exists():
                    return rel_path, False
                # A file nobody in the ledger owns (the database was lost, or a crash long ago).
                # If it is this very clip, adopt it instead of writing a second copy.
                if _size(dest) == row["size"]:
                    _, existing_sha, _ = await asyncio.to_thread(hash_file, dest)
                    if existing_sha == sha:
                        return rel_path, True
            n += 1

    def _complete(self, clip_id: int) -> tuple[str, bool]:
        """Step 3 of filing. Returns (event id, True when a new event was created)."""
        with self.db.transaction() as conn:
            row = conn.execute("SELECT * FROM clips WHERE id=?", (clip_id,)).fetchone()
            now = time.time()
            earlier = conn.execute(
                "SELECT * FROM clips WHERE rel_path=? AND id<>? AND state='complete' AND duplicate_of IS NULL LIMIT 1",
                (row["rel_path"], clip_id),
            ).fetchone()
            if earlier is not None and earlier["event_id"]:
                # Replacement of an earlier upload of the same file: keep its event.
                event_id, created = earlier["event_id"], False
                conn.execute("UPDATE clips SET state='superseded', rel_path=NULL, deleted_at=? WHERE id=?", (now, earlier["id"]))
                conn.execute(
                    "UPDATE events SET clip_id=?, end_ts=? WHERE id=?",
                    (clip_id, row["start_utc"] + (row["duration_s"] or 0), event_id),
                )
            elif row["event_id"]:
                event_id, created = row["event_id"], False
            else:
                event_id = self.events.insert_clip_event(
                    conn, clip_id=clip_id, camera_id=row["camera_id"], start=row["start_utc"], duration=row["duration_s"]
                )
                created = True
            conn.execute(
                "UPDATE clips SET state='complete', event_id=?, completed_at=?, pipeline='pending', pipeline_error=NULL WHERE id=?",
                (event_id, now, clip_id),
            )
            conn.execute(
                "INSERT INTO cameras (id, created_at, last_motion_at) VALUES (?, ?, ?) "
                "ON CONFLICT(id) DO UPDATE SET last_motion_at=MAX(COALESCE(last_motion_at, 0), excluded.last_motion_at)",
                (row["camera_id"], now, row["start_utc"]),
            )
        return event_id, created

    def _reject(self, row, part: Path, reason: str, crc: str, detail: str) -> PutResult:
        """A received clip failed a check: drop it and ask for it again (422)."""
        same_again = row["reject_crc"] == crc and row["reject_reason"] == reason
        attempts = row["reject_count"] + 1 if same_again else 1
        # Give up only when the same bytes arrived intact several times running and still do not
        # play: then the file on the card itself is bad and sending it again cannot help.
        final = reason == "not_playable" and attempts >= REJECTS_BEFORE_FINAL
        if final:
            keep = self.settings.incoming_dir / "rejected" / f"{row['part_name'][:-5]}.mp4"
            try:
                move_file(part, keep)
            except OSError:
                _unlink(part)
            self.db.execute(
                "UPDATE clips SET state='rejected', reject_count=?, reject_reason=?, reject_crc=? WHERE id=?",
                (attempts, reason, crc, row["id"]),
            )
            self.events.record_system(
                "clip_rejected",
                f"{row['src_path']} failed the playable check {attempts} times and was given up",
                data={"volume": row["volume"], "path": row["src_path"], "size": row["size"], "detail": detail,
                      "kept_as": keep.relative_to(self.settings.share_dir).as_posix()},
            )
        else:
            _unlink(part)
            self.db.execute(
                "UPDATE clips SET reject_count=?, reject_reason=?, reject_crc=? WHERE id=?",
                (attempts, reason, crc, row["id"]),
            )
        log.warning("ingest: %s rejected (%s, attempt %d): %s", row["src_path"], reason, attempts, detail)
        return PutResult(422, {"error": reason, "detail": detail[:300], "attempts": attempts, "final": final})

    # ---- helpers ------------------------------------------------------------------------------------

    def _row(self, volume: str, path: str, size: int):
        return self.db.one("SELECT * FROM clips WHERE volume=? AND src_path=? AND size=?", (volume, path, size))

    def _part_offset(self, row) -> int:
        return min(_size(self.settings.incoming_dir / row["part_name"]) or 0, row["size"])

    def _parse(self, norm_path: str) -> sm2.ClipPath:
        """sm2.parse with each root's clock from the configuration (system.card.*_name_times)."""
        card = self.config.doc.system.card
        local = tzrule.get_zone(self.config.doc.system.timezone)
        return sm2.parse(
            norm_path,
            clip_zone=local if card.clip_name_times == "local" else timezone.utc,
            backup_zone=local if card.backup_name_times == "local" else timezone.utc,
        )

    def _check_future(self, parsed: sm2.ClipPath) -> None:
        """A clip time more than 15 minutes ahead means the name's clock is configured wrongly
        (system.card.clip_name_times / backup_name_times). Say so, at most once an hour."""
        ahead = parsed.start_utc.timestamp() - time.time()
        if ahead <= 15 * 60:
            return
        now = time.monotonic()
        if now - self._future_warned_at < 3600:
            return
        self._future_warned_at = now
        setting = "backup_name_times" if parsed.backup else "clip_name_times"
        self.events.record_system(
            "clip_time_in_future",
            f"{parsed.rel_path} is dated {ahead / 3600:.1f} h in the future; check system.card.{setting}",
            data={"path": parsed.rel_path, "ahead_s": int(ahead), "setting": setting},
        )

    def _refusal(self, norm_path: str) -> str | None:
        """Why this path will not be accepted, or None."""
        try:
            parsed = self._parse(norm_path)
        except sm2.PathRejected as exc:
            return exc.reason
        if parsed.backup and not self.config.doc.system.card.archive_backup_folder:
            return "backup_folder_off"
        return None

    def sweep_incoming(self, max_age_s: float = 7 * 86400) -> int:
        """Drop part files nobody finished or nobody owns. Returns files removed."""
        removed = 0
        now = time.time()
        owned = {r["part_name"] for r in self.db.all("SELECT part_name FROM clips WHERE state IN ('partial', 'filing')")}
        try:
            entries = list(self.settings.incoming_dir.iterdir())
        except OSError:
            return 0
        for path in entries:
            if not path.is_file() or not path.name.endswith(".part"):
                continue
            age = now - path.stat().st_mtime
            if (path.name not in owned and age > 3600) or age > max_age_s:
                _unlink(path)
                removed += 1
        return removed


def _size(path: Path) -> int | None:
    try:
        return path.stat().st_size
    except OSError:
        return None


def _unlink(path: Path) -> None:
    try:
        path.unlink()
    except OSError:
        pass
