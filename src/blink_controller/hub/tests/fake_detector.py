"""A stand-in for the object detector, injected into the hub like fake_blink.py stands in for Blink."""

from __future__ import annotations

import asyncio
from pathlib import Path
from typing import Callable

from blink_hub.detect import Detection
from blink_hub.detect_worker import DetectorError, DetectorUnavailable

PERSON_AT_THE_DOOR = Detection("person", "person", 0.92, (0.40, 0.20, 0.20, 0.60))  # bottom-centre (0.5, 0.8)


def walker(i: int) -> Detection:
    """A person who is somewhere else in every frame (one that stays put is a static object and is not counted)."""
    return Detection("person", "person", 0.92, (0.05 * (i % 14), 0.20, 0.20, 0.60))


class FakeDetector:
    """``script(call_index)`` returns the detections for the n-th frame asked about, or raises."""

    name = "fake-detector"

    def __init__(self, script: Callable[[int], list[Detection]] | None = None, unavailable: str | None = None, delay: float = 0.0) -> None:
        self.script = script or (lambda i: [walker(i)])
        self.unavailable = unavailable
        self.delay = delay
        self.calls: list[Path] = []
        self.closed = False

    async def available(self) -> str | None:
        return self.unavailable

    async def detect(self, image: Path) -> list[Detection]:
        if self.unavailable:
            raise DetectorUnavailable(self.unavailable)
        index = len(self.calls)
        self.calls.append(image)
        if self.delay:
            await asyncio.sleep(self.delay)
        return self.script(index)

    def describe(self) -> dict:
        return {"state": "unavailable" if self.unavailable else "ready", "reason": self.unavailable, "detector": self.name,
                "calls": len(self.calls)}

    async def close(self) -> None:
        self.closed = True


def crashing(after: int = 0) -> Callable[[int], list[Detection]]:
    def script(i: int) -> list[Detection]:
        if i >= after:
            raise DetectorError("crashed", "the detector exited")
        return []

    return script
