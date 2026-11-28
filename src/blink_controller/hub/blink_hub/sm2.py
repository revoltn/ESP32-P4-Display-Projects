"""What the Sync Module 2 puts on its USB drive, and how the hub reads a clip's path.

The display does not parse file names; it sends the path as found on the card and the hub does the
parsing here (technical approach 3.6 and 5.3, rules A10-A14).

Two layouts are accepted (research findings 2.2):

    A  blink/YY-MM/YY-MM-DD/HH-MM-SS_<camera>_<seq>.mp4       seen on real drives in 2026
    B  blink/YY-MM/DD-HH-MM-SS_<CameraName>_<cameraID>.mp4    the layout on Blink's support page

``blink_backup/`` (the daily backup written when a plan is active) uses the same naming and parses
the same way; the caller decides whether to accept it.

Which clock the times in a path are written in depends on the folder, so the caller passes the zone
for each root. ``blink_backup/`` was measured on 2026-11-21 to use **local time** (a clip named
16:45 appeared at 18:00 AEST, 08:00 UTC). For ``blink/`` the prior art says UTC; that is the default
until the first per-clip recordings are measured. File timestamps are never used: hosts have been
seen stamping 1980 and 2107 (rule A14).

Provenance: the layout-A file-name and folder patterns and the "anchor on the leading time and the
trailing _<digits>.mp4" rule are adapted from BlinkPi (https://github.com/OVR92/BlinkPi,
src/blink_usb_bridge/sm2.py, commit 0e5d5e2), which is MIT licensed:

    Copyright (c) 2026 the blink-usb-bridge contributors

    Permission is hereby granted, free of charge, to any person obtaining a copy of this software
    and associated documentation files (the "Software"), to deal in the Software without
    restriction, including without limitation the rights to use, copy, modify, merge, publish,
    distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all copies or
    substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
    BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
    NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
    DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

Changes from BlinkPi: layout B and ``blink_backup/`` added, the raw camera name kept beside the
sanitised one, a reason returned for every refusal, camera ids derived for the share.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from datetime import datetime, timezone, tzinfo

CLIPS_ROOT = "blink"
BACKUP_ROOT = "blink_backup"
TMP_DIR = ".tmp"

# Layout A file name: HH-MM-SS_<camera>_<seq>.mp4. The camera may contain underscores, so the
# pattern anchors on the leading time and the trailing _<digits>.mp4.
_FILE_A = re.compile(r"^(\d{2})-(\d{2})-(\d{2})_(.+)_(\d+)\.mp4$", re.IGNORECASE)
# Layout B file name: DD-HH-MM-SS_<CameraName>_<cameraID>.mp4.
_FILE_B = re.compile(r"^(\d{2})-(\d{2})-(\d{2})-(\d{2})_(.+)_([A-Za-z0-9]+)\.mp4$", re.IGNORECASE)
_DAY_DIR = re.compile(r"^(\d{2})-(\d{2})-(\d{2})$")
_MONTH_DIR = re.compile(r"^(\d{2})-(\d{2})$")

_UNSAFE = re.compile(r"[^A-Za-z0-9._-]")
_ID_UNSAFE = re.compile(r"[^a-z0-9_-]")
# Names Windows refuses as folder names; the share is browsed from Windows PCs.
_RESERVED = {"con", "prn", "aux", "nul", *(f"com{i}" for i in range(1, 10)), *(f"lpt{i}" for i in range(1, 10))}

MAX_PATH_LEN = 255


@dataclass(frozen=True)
class ClipPath:
    """A parsed clip path."""

    rel_path: str  # normalised, forward slashes
    layout: str  # "A" or "B"
    backup: bool  # True when under blink_backup/
    start_utc: datetime  # the path's time, read in that root's zone, converted to UTC
    camera_raw: str  # as written by the Sync Module
    camera: str  # sanitised for file names
    seq: str  # sequence number (A) or camera id (B), as text


class PathRejected(ValueError):
    """The path is not a clip the hub can file. ``reason`` is a short machine-readable word."""

    def __init__(self, reason: str, detail: str = "") -> None:
        super().__init__(detail or reason)
        self.reason = reason


def normalise(path: str) -> str:
    """Forward slashes, no leading slash, no empty or dot segments."""
    if not isinstance(path, str) or not path or len(path) > MAX_PATH_LEN:
        raise PathRejected("bad_path", "path is empty or too long")
    if "\x00" in path:
        raise PathRejected("bad_path", "path contains a NUL")
    parts = [p for p in path.replace("\\", "/").split("/") if p != ""]
    if not parts or any(p in (".", "..") for p in parts):
        raise PathRejected("bad_path", "path contains dot segments")
    return "/".join(parts)


def sanitise(name: str) -> str:
    """Replace anything outside ``A-Za-z0-9._-`` with an underscore."""
    return _UNSAFE.sub("_", name)


def camera_id_for(name: str) -> str:
    """A stable, share-safe id for a camera name: lower case, ``a-z0-9_-`` only."""
    cid = _ID_UNSAFE.sub("_", name.strip().lower()).strip("_-")[:48]
    if not cid or cid in _RESERVED:
        cid = f"cam_{cid}" if cid else "camera"
    return cid


def match_key(name: str) -> str:
    """How camera names are compared: letters and digits only, case folded.

    Blink removes spaces from the camera name it writes into file names, so "Back Yard" in the
    Blink app and "BackYard" on the drive must compare equal.
    """
    return re.sub(r"[^a-z0-9]", "", name.casefold())


def parse(path: str, *, clip_zone: tzinfo = timezone.utc, backup_zone: tzinfo = timezone.utc) -> ClipPath:
    """Parse a path from the drive. Raises PathRejected with the reason when it is not a clip.

    ``clip_zone`` / ``backup_zone``: the zone the Sync Module wrote the times in, for ``blink/`` and
    ``blink_backup/`` (configuration ``system.card.clip_name_times`` / ``backup_name_times``).
    """
    rel = normalise(path)
    parts = rel.split("/")
    root = parts[0].lower()
    if root not in (CLIPS_ROOT, BACKUP_ROOT):
        raise PathRejected("not_under_blink", f"{parts[0]!r} is not a clip folder")
    if any(p.lower() == TMP_DIR for p in parts[1:-1]):
        raise PathRejected("in_progress", "files under .tmp are still being written")

    month = _MONTH_DIR.match(parts[1]) if len(parts) >= 3 else None
    if month is None:
        raise PathRejected("layout", "expected blink/YY-MM/...")
    yy, mm = int(month.group(1)), int(month.group(2))

    if len(parts) == 4:
        day = _DAY_DIR.match(parts[2])
        name = _FILE_A.match(parts[3])
        if day is None or name is None:
            raise PathRejected("layout", "expected blink/YY-MM/YY-MM-DD/HH-MM-SS_<camera>_<seq>.mp4")
        if (int(day.group(1)), int(day.group(2))) != (yy, mm):
            raise PathRejected("layout", "day folder does not belong to its month folder")
        dd = int(day.group(3))
        hh, mi, ss = (int(name.group(i)) for i in (1, 2, 3))
        camera_raw, seq, layout = name.group(4), name.group(5), "A"
    elif len(parts) == 3:
        name = _FILE_B.match(parts[2])
        if name is None:
            raise PathRejected("layout", "expected blink/YY-MM/DD-HH-MM-SS_<camera>_<id>.mp4")
        dd, hh, mi, ss = (int(name.group(i)) for i in (1, 2, 3, 4))
        camera_raw, seq, layout = name.group(5), name.group(6), "B"
    else:
        raise PathRejected("layout", "unexpected folder depth")

    zone = backup_zone if root == BACKUP_ROOT else clip_zone
    try:
        start = datetime(2000 + yy, mm, dd, hh, mi, ss, tzinfo=zone).astimezone(timezone.utc)
    except ValueError as exc:
        raise PathRejected("bad_time", str(exc)) from None

    camera = sanitise(camera_raw).strip("._-")
    if not camera:
        raise PathRejected("bad_camera", "camera name is empty after sanitising")

    return ClipPath(
        rel_path=rel,
        layout=layout,
        backup=root == BACKUP_ROOT,
        start_utc=start,
        camera_raw=camera_raw,
        camera=camera,
        seq=seq,
    )
