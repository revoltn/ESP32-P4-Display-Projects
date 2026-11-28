"""Finding clips on the card and deciding when one is ready to upload.

This is the display's side of technical approach 3.6 ("When a clip is ready"), written against a
plain folder so it runs on a PC. The firmware does the same against FatFs.

A file is a candidate when it is under a dated folder of ``blink/`` and ends in ``.mp4``; nothing
under ``blink/.tmp/`` or ``blink_backup/`` is looked at. A candidate is READY when all hold:

1. size >= 64 KiB (rule A5);
2. its size and identity are equal in two scans at least ``settle_s`` apart (rules A6, A17).
   The firmware compares size and first cluster; a PC has no cluster number, so this uses the
   modification time as the second value;
3. its top-level MP4 boxes tile the file exactly and include ``ftyp``, ``moov`` and ``mdat``.

Rule 4 of the design (no host write into the file between the two scans, from the SD write
journal) has no PC equivalent and is not simulated.

The display does not parse file names: it sends paths, and the hub parses them.
"""

from __future__ import annotations

import os
import re
import struct
import time
from dataclasses import dataclass, field
from pathlib import Path

MIN_CLIP_BYTES = 64 * 1024
SETTLE_S = 10.0
CLIPS_ROOT = "blink"
TMP_DIR = ".tmp"

_MONTH_DIR = re.compile(r"^\d{2}-\d{2}$")
_DAY_DIR = re.compile(r"^\d{2}-\d{2}-\d{2}$")


@dataclass(frozen=True)
class Candidate:
    path: str  # relative to the card root, forward slashes: what is sent to the hub
    size: int
    stamp: int  # stands in for the first cluster
    file: Path


def list_candidates(card_root: Path) -> list[Candidate]:
    """Every ``.mp4`` in a dated folder of ``blink/``. Newest first (paths sort by time)."""
    out: list[Candidate] = []
    root = card_root / CLIPS_ROOT
    try:
        months = sorted(os.scandir(root), key=lambda e: e.name)
    except OSError:
        return out  # no blink/ folder: the drive is not formatted by the Sync Module yet
    for month in months:
        if not month.is_dir() or not _MONTH_DIR.match(month.name):
            continue  # also skips .tmp
        for entry in os.scandir(month.path):
            if entry.is_file() and entry.name.lower().endswith(".mp4"):
                _add(out, card_root, Path(entry.path))  # layout B: files directly in YY-MM/
            elif entry.is_dir() and _DAY_DIR.match(entry.name):
                for item in os.scandir(entry.path):
                    if item.is_file() and item.name.lower().endswith(".mp4"):
                        _add(out, card_root, Path(item.path))  # layout A: YY-MM/YY-MM-DD/
    out.sort(key=lambda c: c.path, reverse=True)
    return out


def _add(out: list[Candidate], card_root: Path, file: Path) -> None:
    try:
        stat = file.stat()
    except OSError:
        return  # a torn directory entry: try again next scan (rule A9)
    out.append(Candidate(path=file.relative_to(card_root).as_posix(), size=stat.st_size, stamp=stat.st_mtime_ns, file=file))


def mp4_is_whole(file: Path, size: int) -> tuple[bool, str]:
    """Do the top-level boxes tile the file exactly, with ftyp, moov and mdat present?

    Needs one 16-byte read per box: a few sectors on the card, whatever the clip's length.
    """
    seen: set[bytes] = set()
    pos = 0
    try:
        with open(file, "rb") as fh:
            while pos < size:
                fh.seek(pos)
                header = fh.read(16)
                if len(header) < 8:
                    return False, "box header cut short"
                box_size, box_type = struct.unpack(">I4s", header[:8])
                if box_size == 1:  # 64-bit size follows the type
                    if len(header) < 16:
                        return False, "box header cut short"
                    box_size = struct.unpack(">Q", header[8:16])[0]
                    minimum = 16
                elif box_size == 0:  # box runs to the end of the file
                    box_size = size - pos
                    minimum = 8
                else:
                    minimum = 8
                if box_size < minimum or pos + box_size > size:
                    return False, f"box {box_type!r} runs past the end of the file"
                seen.add(box_type)
                pos += box_size
    except OSError as exc:
        return False, f"read error: {exc}"
    missing = [name.decode() for name in (b"ftyp", b"moov", b"mdat") if name not in seen]
    if missing:
        return False, "missing " + ", ".join(missing)
    return True, ""


@dataclass
class ScanResult:
    ready: list[Candidate] = field(default_factory=list)
    waiting: dict[str, str] = field(default_factory=dict)  # path -> why not yet


class Scanner:
    """Remembers what the previous scans saw, so stability can be judged across scans."""

    def __init__(self, card_root: Path, *, settle_s: float = SETTLE_S, min_bytes: int = MIN_CLIP_BYTES) -> None:
        self.card_root = card_root
        self.settle_s = settle_s
        self.min_bytes = min_bytes
        self._first_seen: dict[str, tuple[int, int, float]] = {}  # path -> (size, stamp, when first seen like this)

    def scan(self) -> ScanResult:
        now = time.monotonic()
        result = ScanResult()
        current: dict[str, tuple[int, int, float]] = {}
        for cand in list_candidates(self.card_root):
            before = self._first_seen.get(cand.path)
            if before is not None and before[:2] == (cand.size, cand.stamp):
                since = before[2]
            else:
                since = now  # new, or it changed: the clock starts again
            current[cand.path] = (cand.size, cand.stamp, since)
            if cand.size < self.min_bytes:
                result.waiting[cand.path] = "too_small"
            elif now - since < self.settle_s or (before is None and self.settle_s > 0):
                result.waiting[cand.path] = "settling"
            else:
                whole, why = mp4_is_whole(cand.file, cand.size)
                if whole:
                    result.ready.append(cand)
                else:
                    result.waiting[cand.path] = f"not_whole_mp4: {why}"
        self._first_seen = current
        return result
