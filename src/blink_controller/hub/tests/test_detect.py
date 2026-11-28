"""The pure detection rules (N1 design 1.2) and zones: no model, no files."""

from __future__ import annotations

import pytest

from blink_hub import detect, zones
from blink_hub.config_models import ObjectsCfg, ZoneCfg
from blink_hub.detect import Detection, Frame

CFG = ObjectsCfg()  # min_score 0.5, strong_score 0.8, min_frames 2, ignore_static


def person(score: float, box=(0.4, 0.2, 0.2, 0.6)) -> Detection:
    return Detection("person", "person", score, box)


def car(score: float, box=(0.1, 0.5, 0.3, 0.2)) -> Detection:
    return Detection("vehicle", "car", score, box)


def passing(i: int, score: float = 0.9) -> Detection:
    """A car in a different place in every frame, so it is never static."""
    return car(score, (0.1 + 0.1 * i, 0.5, 0.3, 0.2))


def clip(*per_frame: list[Detection]) -> list[Frame]:
    return [Frame(float(i), list(d)) for i, d in enumerate(per_frame)]


def zone(kind: str, polygon, enabled: bool = True, zid: str = "z1") -> ZoneCfg:
    return ZoneCfg(id=zid, camera_id="front", name=zid.upper(), kind=kind, polygon=polygon, enabled=enabled)


LOWER_HALF = [(0, 0.5), (1, 0.5), (1, 1), (0, 1)]
UPPER_HALF = [(0, 0), (1, 0), (1, 0.5), (0, 0.5)]


# ---- the frame plan -------------------------------------------------------------------------------


@pytest.mark.parametrize(
    "duration, count",
    [(0.0, 6), (1.0, 6), (3.0, 6), (3.2, 7), (6.0, 12), (10.0, 20), (12.0, 24), (60.0, 24)],
)
def test_frame_plan_is_ceil_two_per_second_between_six_and_twenty_four(duration, count):
    plan = detect.frame_plan(duration)
    assert len(plan) == count
    assert plan == sorted(plan) and plan[0] == 0.0 and (not duration or plan[-1] < duration)


def test_frame_plan_honours_a_lower_maximum_but_never_fewer_than_six():
    assert len(detect.frame_plan(30, max_frames=10)) == 10
    assert len(detect.frame_plan(30, max_frames=6)) == 6


# ---- counting labels --------------------------------------------------------------------------------


def test_a_label_needs_two_frames_at_the_score_or_one_strong_frame():
    two = detect.aggregate(clip([person(0.6)], [], [person(0.55)], []), CFG)
    assert two.labels == {"person": {"score": 0.6, "frames": 2}}
    strong = detect.aggregate(clip([], [person(0.85)], [], []), CFG)
    assert strong.labels["person"]["score"] == 0.85
    weak_once = detect.aggregate(clip([], [person(0.7)], [], [], []), CFG)
    assert weak_once.labels == {}
    below = detect.aggregate(clip([person(0.45)], [person(0.45, (0.1, 0.2, 0.2, 0.6))], [person(0.45, (0.6, 0.2, 0.2, 0.6))]), CFG)
    assert below.labels == {}  # three frames, but under min_score


def test_detections_under_the_floor_and_beyond_six_a_frame_are_dropped():
    crowd = [person(0.9 - i * 0.05, (i * 0.1, 0.1, 0.05, 0.2)) for i in range(8)]
    frames = clip(crowd, crowd)
    out = detect.aggregate(frames, CFG)
    assert len(out.hits) == 12  # six a frame, the best six
    assert detect.prefilter([person(0.19), person(0.2)]) == [person(0.2)]


def test_kinds_are_counted_apart():
    out = detect.aggregate(clip([person(0.9), passing(0, 0.6)], [passing(1, 0.7)], [passing(2, 0.65)]), CFG)
    assert set(out.labels) == {"person", "vehicle"}
    assert out.labels["vehicle"]["frames"] == 3 and out.labels["person"]["frames"] == 1


# ---- the best frame -------------------------------------------------------------------------------


def test_best_frame_is_the_highest_person_else_the_highest_of_any_counted_label():
    out = detect.aggregate(clip([passing(0, 0.95)], [person(0.6)], [person(0.7), passing(2)], [passing(3)]), CFG)
    assert out.best is not None and out.best[0] == 2 and out.best[1].kind == "person"
    cars_only = detect.aggregate(clip([passing(0, 0.6)], [passing(1, 0.9)], [passing(2, 0.7)]), CFG)
    assert cars_only.best is not None and cars_only.best[0] == 1
    assert detect.aggregate(clip([], [person(0.3)]), CFG).best is None


# ---- static objects -------------------------------------------------------------------------------


def test_a_parked_car_present_in_80_percent_of_the_frames_does_not_count():
    parked = [car(0.9)] * 5
    frames = clip(*[[d] for d in parked], [])  # in 5 of 6 frames
    out = detect.aggregate(frames, CFG)
    assert out.labels == {} and out.static == 5
    kept = detect.aggregate(frames, ObjectsCfg(ignore_static=False))
    assert "vehicle" in kept.labels


def test_a_car_that_drives_through_is_not_static_and_a_walker_beside_a_parked_car_still_counts():
    moving = [car(0.9, (0.05 * i, 0.5, 0.3, 0.2)) for i in range(6)]
    assert "vehicle" in detect.aggregate(clip(*[[d] for d in moving]), CFG).labels
    frames = clip(*[[car(0.9), person(0.8, (0.1 * i, 0.2, 0.15, 0.5))] for i in range(6)])
    out = detect.aggregate(frames, CFG)
    assert set(out.labels) == {"person"} and out.static == 6


def test_a_person_who_stays_still_for_the_whole_clip_still_counts():
    out = detect.aggregate(clip(*[[person(0.9)] for _ in range(6)]), CFG)
    assert set(out.labels) == {"person"} and out.static == 0


def test_overlap_below_085_is_not_static_and_a_short_clip_is_never_judged_static():
    shifted = [car(0.9, (0.1 + 0.06 * i, 0.5, 0.3, 0.2)) for i in range(6)]  # drifts: IoU with the first falls under 0.85
    assert detect.static_marks([[d] for d in shifted]) == set()
    assert detect.static_marks([[car(0.9)], [car(0.9)]]) == set()  # two frames say nothing


# ---- zones ----------------------------------------------------------------------------------------


def test_the_anchor_is_the_bottom_centre_and_zones_are_polygons():
    assert zones.anchor((0.4, 0.2, 0.2, 0.6)) == pytest.approx((0.5, 0.8))
    tri = [(0, 0), (1, 0), (0, 1)]
    assert zones.point_in_polygon(0.2, 0.2, tri) and not zones.point_in_polygon(0.8, 0.8, tri)
    notch = [(0, 0), (1, 0), (1, 1), (0.5, 0.4), (0, 1)]  # concave
    assert zones.point_in_polygon(0.1, 0.5, notch) and not zones.point_in_polygon(0.5, 0.9, notch)


def test_an_ignore_zone_removes_detections_standing_in_it_by_their_feet():
    street = zone("ignore", UPPER_HALF)
    # Head and body reach into the upper half, but the feet (y = 0.8) are in the lower half: counts.
    on_drive = person(0.9, (0.4, 0.2, 0.2, 0.6))
    # Feet at y = 0.4: in the street zone: dropped.
    on_street = person(0.9, (0.4, 0.1, 0.1, 0.3))
    out = detect.aggregate(clip([on_drive, on_street], [on_drive, on_street]), CFG, [street])
    assert out.ignored == 2 and [d.box for _, d in out.hits] == [on_drive.box] * 2


def test_disabled_and_include_zones_do_not_ignore():
    off = zone("ignore", UPPER_HALF, enabled=False)
    inc = zone("include", UPPER_HALF)
    frames = clip([person(0.9, (0.4, 0.1, 0.1, 0.3))], [person(0.9, (0.4, 0.1, 0.1, 0.3))])
    assert detect.aggregate(frames, CFG, [off, inc]).labels.get("person")


def test_zones_hit_names_only_enabled_include_zones_that_were_asked_for():
    a = zone("include", LOWER_HALF, zid="a")
    b = zone("include", UPPER_HALF, zid="b")
    c = zone("ignore", LOWER_HALF, zid="c")
    assert [z.id for z in zones.zones_hit((0.4, 0.2, 0.2, 0.6), [a, b, c], ["a", "b", "c"])] == ["a"]
    assert zones.zones_hit((0.4, 0.2, 0.2, 0.6), [a], ["b"]) == []


def test_the_stored_analysis_keeps_every_frame_so_thresholds_can_be_replayed():
    frames = clip([person(0.9)], [], [person(0.6)])
    out = detect.aggregate(frames, CFG)
    doc = detect.analysis_dict(frames, out, detector="d", partial=False, planned=3, elapsed_ms=12)
    assert doc["state"] == "done" and len(doc["frames"]) == 3 and doc["frames"][0]["d"][0][:3] == ["person", "person", 0.9]
    assert doc["best"]["f"] == 0 and doc["hits"][0]["k"] == "person" and doc["labels"]["person"]["frames"] == 2
