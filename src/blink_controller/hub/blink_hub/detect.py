"""What moved in a clip: the pure part of detection (N1 design 1.2).

Nothing here touches OpenCV, files or the clock, so every rule is tested with made-up detections.
The model runs elsewhere (``detect_worker.py``); this module plans which frames to look at and turns
the per-frame detections into labels:

1. keep detections scoring at least ``FLOOR``, at most ``MAX_PER_FRAME`` per frame;
2. drop those whose bottom-centre lies in an enabled ``ignore`` zone;
3. a track present in 80 % of the frames, its box overlapping the first one by at least 0.85, is
   *static* (a parked car) and does not count; a person is never judged static;
4. a label counts when ``min_frames`` frames score ``min_score`` or more, or one frame scores
   ``strong_score`` or more;
5. the best frame is the one with the highest person score, else the highest of any counted label.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from typing import Any, Sequence

from .config_models import ObjectsCfg, ZoneCfg
from .zones import is_ignored

FLOOR = 0.2
MAX_PER_FRAME = 6
MIN_FRAMES_PLANNED = 6
STATIC_PRESENCE = 0.8
STATIC_IOU = 0.85
STATIC_MIN_FRAMES = 3  # with fewer frames "present in 80 %" says nothing
ANALYSIS_VERSION = 1

KINDS = ("person", "vehicle", "animal")

# COCO class index -> (kind, class name). The other 70-odd classes are dropped where they are found.
COCO_KINDS: dict[int, tuple[str, str]] = {
    0: ("person", "person"),
    1: ("vehicle", "bicycle"),
    2: ("vehicle", "car"),
    3: ("vehicle", "motorcycle"),
    5: ("vehicle", "bus"),
    7: ("vehicle", "truck"),
    14: ("animal", "bird"),
    15: ("animal", "cat"),
    16: ("animal", "dog"),
    17: ("animal", "horse"),
    18: ("animal", "sheep"),
    19: ("animal", "cow"),
    21: ("animal", "bear"),
}


@dataclass(frozen=True)
class Detection:
    kind: str
    label: str  # the COCO class: person, car, dog, ...
    score: float
    box: tuple[float, float, float, float]  # x, y, width, height as fractions of the frame

    def as_list(self) -> list[Any]:
        return [self.kind, self.label, round(self.score, 3), [round(v, 4) for v in self.box]]

    @classmethod
    def from_list(cls, raw: Sequence[Any]) -> "Detection":
        box = raw[3]
        return cls(str(raw[0]), str(raw[1]), float(raw[2]), (float(box[0]), float(box[1]), float(box[2]), float(box[3])))


@dataclass
class Frame:
    t_s: float
    dets: list[Detection] = field(default_factory=list)


def frame_plan(duration_s: float, max_frames: int = 24) -> list[float]:
    """Times (seconds into the clip) of the frames to look at: ceil(2 x duration), at least 6, at most ``max_frames``."""
    duration = max(0.0, duration_s)
    n = min(max(MIN_FRAMES_PLANNED, math.ceil(2 * duration)), max(MIN_FRAMES_PLANNED, max_frames))
    return [round(i * duration / n, 3) for i in range(n)]


def iou(a: Sequence[float], b: Sequence[float]) -> float:
    w = min(a[0] + a[2], b[0] + b[2]) - max(a[0], b[0])
    h = min(a[1] + a[3], b[1] + b[3]) - max(a[1], b[1])
    if w <= 0 or h <= 0:
        return 0.0
    inter = w * h
    union = a[2] * a[3] + b[2] * b[3] - inter
    return inter / union if union > 0 else 0.0


def prefilter(dets: Sequence[Detection]) -> list[Detection]:
    """Rule 1: at least FLOOR, best six."""
    kept = [d for d in dets if d.score >= FLOOR]
    kept.sort(key=lambda d: -d.score)
    return kept[:MAX_PER_FRAME]


def static_marks(frames: Sequence[Sequence[Detection]]) -> set[tuple[int, int]]:
    """Rule 3: (frame index, detection index) of every detection on a static track."""
    total = len(frames)
    if total < STATIC_MIN_FRAMES:
        return set()
    tracks: list[tuple[Detection, list[tuple[int, int]]]] = []  # first detection, members
    for i, dets in enumerate(frames):
        for j, det in enumerate(dets):
            for first, members in tracks:
                if first.label == det.label and members[-1][0] != i and iou(first.box, det.box) >= STATIC_IOU:
                    members.append((i, j))
                    break
            else:
                tracks.append((det, [(i, j)]))
    marked: set[tuple[int, int]] = set()
    for _, members in tracks:
        if len(members) >= STATIC_PRESENCE * total:
            marked.update(members)
    return marked


@dataclass
class Outcome:
    labels: dict[str, dict[str, Any]]  # kind -> {"score", "frames"}
    hits: list[tuple[int, Detection]]  # counted detections: frame index, detection
    best: tuple[int, Detection] | None
    static: int
    ignored: int


def aggregate(frames: Sequence[Frame], cfg: ObjectsCfg, camera_zones: Sequence[ZoneCfg] = ()) -> Outcome:
    """Rules 1-5. ``camera_zones`` are the zones of this clip's camera."""
    kept: list[list[Detection]] = []
    ignored = 0
    for frame in frames:
        dets = prefilter(frame.dets)
        left = [d for d in dets if not is_ignored(d.box, camera_zones)]
        ignored += len(dets) - len(left)
        kept.append(left)
    # A person who stands or sits still still counts (someone waiting at a door); only things like a parked car do not.
    marks = {(i, j) for i, j in static_marks(kept) if kept[i][j].kind != "person"} if cfg.ignore_static else set()
    live = [[d for j, d in enumerate(dets) if (i, j) not in marks] for i, dets in enumerate(kept)]

    labels: dict[str, dict[str, Any]] = {}
    for kind in KINDS:
        scores = [max((d.score for d in dets if d.kind == kind), default=0.0) for dets in live]
        strong = max(scores, default=0.0)
        frames_ok = sum(1 for s in scores if s >= cfg.min_score)
        if frames_ok >= cfg.min_frames or strong >= cfg.strong_score:
            labels[kind] = {"score": round(strong, 3), "frames": frames_ok}
    hits = [(i, d) for i, dets in enumerate(live) for d in dets if d.kind in labels and d.score >= cfg.min_score]
    people = [h for h in hits if h[1].kind == "person"]
    pool = people or hits
    best = max(pool, key=lambda h: h[1].score) if pool else None
    return Outcome(labels=labels, hits=hits, best=best, static=len(marks), ignored=ignored)


def analysis_dict(
    frames: Sequence[Frame], outcome: Outcome, *, detector: str, partial: bool, planned: int, elapsed_ms: int
) -> dict[str, Any]:
    """The record stored in ``events.data.analysis``. Per-frame detections are kept so thresholds can be replayed."""
    best = None
    if outcome.best is not None:
        i, det = outcome.best
        best = {"f": i, "t": frames[i].t_s, "k": det.kind, "s": round(det.score, 3), "b": [round(v, 4) for v in det.box]}
    return {
        "v": ANALYSIS_VERSION,
        "state": "done",
        "detector": detector,
        "planned": planned,
        "partial": partial,
        "ms": elapsed_ms,
        "labels": outcome.labels,
        "hits": [{"f": i, "k": d.kind, "l": d.label, "s": round(d.score, 3), "b": [round(v, 4) for v in d.box]} for i, d in outcome.hits],
        "static": outcome.static,
        "ignored": outcome.ignored,
        "best": best,
        "frames": [{"t": f.t_s, "d": [d.as_list() for d in prefilter(f.dets)]} for f in frames],
    }
