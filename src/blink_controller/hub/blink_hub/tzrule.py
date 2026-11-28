"""Time-zone helpers.

The hub works with IANA zone names (``Australia/Brisbane``). The display has no zone database, so
the hub hands it the equivalent POSIX ``TZ`` rule (``AEST-10``), which newlib's ``setenv("TZ")``
understands (technical approach 5.12).

The rule is not kept in a table here: every compiled zone file (TZif version 2 and later) ends
with a footer holding exactly that string, so it is read from the same data ``zoneinfo`` uses.
"""

from __future__ import annotations

import zoneinfo
from functools import lru_cache
from importlib import resources
from pathlib import Path
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError


def is_valid_zone(name: str) -> bool:
    try:
        get_zone(name)
    except (ZoneInfoNotFoundError, ValueError):
        return False
    return True


@lru_cache(maxsize=64)
def get_zone(name: str) -> ZoneInfo:
    if not name or name.startswith(("/", ".")) or ".." in name or "\\" in name:
        raise ValueError(f"not a zone name: {name!r}")
    return ZoneInfo(name)


def _zone_bytes(name: str) -> bytes | None:
    parts = name.split("/")
    for base in zoneinfo.TZPATH:
        candidate = Path(base).joinpath(*parts)
        try:
            if candidate.is_file():
                return candidate.read_bytes()
        except OSError:
            continue
    try:
        node = resources.files("tzdata.zoneinfo").joinpath(*parts)
        if node.is_file():
            return node.read_bytes()
    except (ModuleNotFoundError, OSError, ValueError):
        pass
    return None


@lru_cache(maxsize=64)
def posix_tz(name: str) -> str:
    """The POSIX TZ rule for an IANA zone, for example ``AEST-10`` for ``Australia/Brisbane``.

    Raises ValueError when the zone is unknown or its file carries no rule.
    """
    get_zone(name)  # validates the name before any file access
    data = _zone_bytes(name)
    if data is None or data[:4] != b"TZif":
        raise ValueError(f"no zone file for {name!r}")
    # Footer: "\n<rule>\n" at the very end of a version 2+ file.
    if not data.endswith(b"\n"):
        raise ValueError(f"zone file for {name!r} has no footer")
    start = data.rfind(b"\n", 0, len(data) - 1)
    rule = data[start + 1 : -1].decode("ascii", "strict").strip()
    if start < 0 or not rule:
        raise ValueError(f"zone file for {name!r} has an empty rule")
    return rule
