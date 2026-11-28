"""tools/detect_replay.py: the label report over clips already on a share (read only)."""

from __future__ import annotations

import argparse
from pathlib import Path

import detect_replay
from PIL import Image

from fake_detector import FakeDetector, walker


def args_for(share: Path, **kw) -> argparse.Namespace:
    values = dict(share=share, model=None, data=None, camera=[], limit=None, max_frames=None, json=None, ffmpeg="ffmpeg", ffprobe="ffprobe")
    values.update(kw)
    return argparse.Namespace(**values)


def test_lighting_calls_grey_pictures_infrared_and_dark_colour_dark(tmp_path):
    grey = tmp_path / "ir.jpg"
    Image.new("RGB", (64, 36), (120, 120, 120)).save(grey)
    night = tmp_path / "night.jpg"
    Image.new("RGB", (64, 36), (10, 12, 40)).save(night)
    day = tmp_path / "day.jpg"
    Image.new("RGB", (64, 36), (180, 120, 60)).save(day)
    assert [detect_replay.lighting(*detect_replay.frame_character(p)) for p in (grey, night, day)] == ["ir", "dark", "day"]


async def test_the_replay_labels_clips_on_a_share_and_leaves_it_untouched(running, card, tmp_path):
    running.hub.detector = FakeDetector(lambda i: [walker(i)])
    await running.sim(card, limit=3)
    share = running.share
    before = sorted((p.relative_to(share).as_posix(), p.stat().st_size, p.stat().st_mtime_ns) for p in share.rglob("*") if p.is_file())
    data = await detect_replay.analyse(args_for(share, data=running.hub.settings.data_dir), FakeDetector(lambda i: [walker(i)]))
    after = sorted((p.relative_to(share).as_posix(), p.stat().st_size, p.stat().st_mtime_ns) for p in share.rglob("*") if p.is_file())
    assert before == after  # read only

    clips = data["clips"]
    assert len(clips) == 3 and all("error" not in c for c in clips)
    assert all(c["labels"].get("person") and c["event"] and c["event"].startswith("ev_") for c in clips)  # event ids come from the database
    text = detect_replay.report(data)
    assert "3 clip(s) analysed" in text and "nothing 0" in text and "person" in text
    assert "examples (score)" in text and "lighting:" in text


async def test_the_replay_reports_clips_it_cannot_play(tmp_path):
    clips = tmp_path / "clips" / "front" / "2026" / "11" / "01"
    clips.mkdir(parents=True)
    (clips / "front_2026-11-01_10-00-00.mp4").write_bytes(b"not a video")
    data = await detect_replay.analyse(args_for(tmp_path), FakeDetector())
    assert data["clips"][0]["error"].startswith("unplayable")
    assert "failed: " in detect_replay.report(data)
