"""Is a folder its own mount, or part of the container's own filesystem?

In the container, ``/share`` (clips, stills, config) and ``/data`` (database, keys, Blink session)
must be folders on the server mapped in from outside. If a mapping is missing, Docker quietly lets
the hub write into the container's own layer, and everything is lost when the container is
recreated. With ``BLINK_HUB_REQUIRE_MOUNTS=true`` (set in the image) the hub refuses to start then.

The answer comes from ``/proc/self/mountinfo`` (Linux): the mount a path lives on is the longest
mount point that contains it. A path whose mount point is ``/`` is on the container's own
filesystem.
"""

from __future__ import annotations

import os
from dataclasses import asdict, dataclass
from pathlib import Path

MOUNTINFO = Path("/proc/self/mountinfo")


@dataclass(frozen=True)
class Mount:
    point: str  # where it is mounted, e.g. /share
    root: str  # the folder of the source filesystem that is mounted there, e.g. /media_share/Blink
    fstype: str  # e.g. fuse.shfs, zfs, overlay, ext4
    source: str  # e.g. shfs


def _unescape(field: str) -> str:
    # mountinfo writes space, tab, newline and backslash as \040, \011, \012, \134.
    return field.replace("\\040", " ").replace("\\011", "\t").replace("\\012", "\n").replace("\\134", "\\")


def parse_mountinfo(text: str) -> list[Mount]:
    mounts = []
    for line in text.splitlines():
        left, sep, right = line.partition(" - ")
        fields, tail = left.split(), right.split()
        if not sep or len(fields) < 5 or len(tail) < 2:
            continue
        mounts.append(Mount(point=_unescape(fields[4]), root=_unescape(fields[3]), fstype=tail[0], source=_unescape(tail[1])))
    return mounts


def mount_for(path: Path, mounts: list[Mount]) -> Mount | None:
    """The mount holding ``path`` (resolved), or None when nothing matches."""
    # mountinfo is Linux; on another system (tests on Windows) the path is read as POSIX as given.
    target = os.path.realpath(path) if os.name == "posix" else Path(path).as_posix()
    best: Mount | None = None
    for m in mounts:
        point = m.point.rstrip("/") or "/"
        inside = target == point or point == "/" or target.startswith(point + "/")
        if inside and (best is None or len(point) >= len(best.point.rstrip("/") or "/")):
            best = m  # later lines win on a tie: they are mounted over earlier ones
    return best


@dataclass(frozen=True)
class Where:
    path: str
    known: bool  # mountinfo could be read
    own_mount: bool  # the path is on a mount of its own, not on the container's root filesystem
    mount: Mount | None

    def as_dict(self) -> dict:
        return {"path": self.path, "known": self.known, "own_mount": self.own_mount,
                "mount": asdict(self.mount) if self.mount else None}

    def describe(self) -> str:
        if not self.known:
            return f"{self.path}: cannot tell (no /proc/self/mountinfo)"
        if self.mount is None:
            return f"{self.path}: no mount found"
        m = self.mount
        where = "its own mount" if self.own_mount else "the container's own filesystem"
        return f"{self.path}: on {where} ({m.fstype} {m.source}:{m.root} at {m.point})"


def where(path: Path, mountinfo: Path = MOUNTINFO) -> Where:
    try:
        mounts = parse_mountinfo(mountinfo.read_text(encoding="utf-8", errors="replace"))
    except OSError:
        return Where(Path(path).as_posix(), known=False, own_mount=False, mount=None)
    m = mount_for(path, mounts)
    return Where(Path(path).as_posix(), known=True, own_mount=m is not None and (m.point.rstrip("/") or "/") != "/", mount=m)
