"""Zones: polygons drawn on a camera's picture, as fractions of its width and height (FR-ZONE).

A detection is placed by the bottom-centre of its box, where a person's feet or a car's wheels
are: that point on the ground is what a drawn zone is about. ``ignore`` zones remove detections
before they are counted; ``include`` zones are what a rule's ``required_zones`` ask for.

Pure functions, no I/O.
"""

from __future__ import annotations

from typing import Iterable, Sequence

from .config_models import ZoneCfg

Box = Sequence[float]  # x, y, width, height as fractions of the picture


def anchor(box: Box) -> tuple[float, float]:
    """Bottom-centre of a box."""
    return box[0] + box[2] / 2.0, box[1] + box[3]


def point_in_polygon(x: float, y: float, polygon: Sequence[Sequence[float]]) -> bool:
    """Ray casting. A point exactly on an edge may fall either way; zones are drawn by hand."""
    inside = False
    n = len(polygon)
    for i in range(n):
        x1, y1 = polygon[i]
        x2, y2 = polygon[(i + 1) % n]
        if (y1 > y) != (y2 > y):
            if x < (x2 - x1) * (y - y1) / (y2 - y1) + x1:
                inside = not inside
    return inside


def in_zone(box: Box, zone: ZoneCfg) -> bool:
    x, y = anchor(box)
    return point_in_polygon(x, y, zone.polygon)


def is_ignored(box: Box, zones: Iterable[ZoneCfg]) -> bool:
    """Is the box inside any enabled ``ignore`` zone? ``zones`` are one camera's zones."""
    return any(z.enabled and z.kind == "ignore" and in_zone(box, z) for z in zones)


def zones_hit(box: Box, zones: Iterable[ZoneCfg], wanted: Iterable[str]) -> list[ZoneCfg]:
    """The enabled ``include`` zones among ``wanted`` (ids) that contain the box."""
    ids = set(wanted)
    return [z for z in zones if z.id in ids and z.enabled and z.kind == "include" and in_zone(box, z)]
