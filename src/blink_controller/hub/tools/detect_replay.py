#!/usr/bin/env python3
"""Run the detector over clips already on a share and print what it would have labelled.

The gate before any alert rule is switched on (N1 design, section 4): a label report with counts per
camera and label, example clips, and how the night infrared clips fared. Offline and read-only: the
share (and the hub's database, if given) is only read; frames go to a temporary folder.

    uv run python tools/detect_replay.py --share /path/to/share --limit 300
    uv run python tools/detect_replay.py --share /path/to/share --data /path/to/data --camera driveway --json report.json

Zones and the detection settings come from ``<share>/config/config.json`` when it is valid, so the
report matches what the hub would do. ``--data`` (the hub's private folder) is only used to print
event ids instead of file paths as examples; it is opened read-only.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import shutil
import sqlite3
import sys
import tempfile
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any

from PIL import Image

from blink_hub import detect, ffmpeg
from blink_hub.config_models import ConfigDoc, ObjectsCfg, ZoneCfg
from blink_hub.detect_worker import Detector, DetectorError, DetectorUnavailable, WorkerDetector
from blink_hub.models import YOLOX_S

SAMPLE_WIDTH = 640
DARK_LUMA = 50.0
GREY_SPREAD = 6.0  # mean difference between the colour channels below which a picture is "infrared grey"
EXAMPLES = 3


def frame_character(path: Path) -> tuple[float, float]:
    """(mean luminance 0-255, mean spread between the colour channels): a night infrared frame is dark and grey."""
    with Image.open(path) as opened:
        im = opened.convert("RGB").resize((64, 36))
    raw = im.tobytes()
    pixels = [(raw[i], raw[i + 1], raw[i + 2]) for i in range(0, len(raw), 3)]
    luma = sum(0.299 * r + 0.587 * g + 0.114 * b for r, g, b in pixels) / len(pixels)
    spread = sum(max(p) - min(p) for p in pixels) / len(pixels)
    return luma, spread


def lighting(luma: float, spread: float) -> str:
    if spread < GREY_SPREAD:
        return "ir"  # greyscale: the camera's infrared mode (or a very dark scene)
    return "dark" if luma < DARK_LUMA else "day"


def load_config(share: Path) -> tuple[ObjectsCfg, list[ZoneCfg]]:
    try:
        doc = ConfigDoc.model_validate_json((share / "config" / "config.json").read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        print("note: no valid config/config.json on the share; using the default settings and no zones", file=sys.stderr)
        return ObjectsCfg(), []
    return doc.system.detection.objects, list(doc.system.zones)


def event_ids(data_dir: Path | None) -> dict[str, str]:
    if data_dir is None:
        return {}
    db = data_dir / "hub.sqlite"
    try:
        conn = sqlite3.connect(f"file:{db.as_posix()}?mode=ro", uri=True)
        try:
            return {r[0]: r[1] for r in conn.execute("SELECT rel_path, event_id FROM clips WHERE rel_path IS NOT NULL AND event_id IS NOT NULL")}
        finally:
            conn.close()
    except sqlite3.Error as exc:
        print(f"note: cannot read {db}: {exc}", file=sys.stderr)
        return {}


def find_clips(share: Path, cameras: list[str], limit: int | None) -> list[tuple[str, Path]]:
    clips: list[tuple[str, Path]] = []
    root = share / "clips"
    for cam_dir in sorted(p for p in root.iterdir() if p.is_dir()) if root.is_dir() else []:
        if cameras and cam_dir.name not in cameras:
            continue
        clips += [(cam_dir.name, p) for p in cam_dir.rglob("*.mp4")]
    clips.sort(key=lambda item: item[1].stat().st_mtime, reverse=True)  # newest first
    return clips[:limit] if limit else clips


async def analyse(args: argparse.Namespace, detector: Detector | None = None) -> dict[str, Any]:
    objects, all_zones = load_config(args.share)
    objects = objects.model_copy(update={"max_frames": args.max_frames or objects.max_frames})
    detector = detector or WorkerDetector(args.model, timeout_s=30.0)
    problem = await detector.available()
    if problem:
        sys.exit(f"the detector is unavailable ({problem}): model file {args.model}")
    mapping = event_ids(args.data)
    results: list[dict[str, Any]] = []
    scratch = Path(tempfile.mkdtemp(prefix="detect-replay-"))
    try:
        clips = find_clips(args.share, args.camera, args.limit)
        for n, (camera, clip) in enumerate(clips, start=1):
            rel = clip.relative_to(args.share).as_posix()
            probe = await asyncio.to_thread(ffmpeg.probe, args.ffprobe, clip)
            row: dict[str, Any] = {"camera": camera, "clip": rel, "event": mapping.get(rel)}
            if not probe.ok:
                results.append({**row, "error": f"unplayable: {probe.reason}"})
                continue
            plan = detect.frame_plan(probe.duration_s, objects.max_frames)
            work = scratch / "frames"
            shutil.rmtree(work, ignore_errors=True)
            files = await asyncio.to_thread(ffmpeg.extract_sampled, args.ffmpeg, clip, work, SAMPLE_WIDTH, probe.duration_s, len(plan), 60)
            if not files:
                results.append({**row, "error": "no frames"})
                continue
            frames: list[detect.Frame] = []
            try:
                for i, f in enumerate(files[: len(plan)]):
                    frames.append(detect.Frame(plan[i], await detector.detect(f)))
            except (DetectorError, DetectorUnavailable) as exc:
                results.append({**row, "error": f"detector: {exc}"})
                continue
            look = [frame_character(f) for f in files[:: max(1, len(files) // 3)]]
            luma = sum(v[0] for v in look) / len(look)
            spread = sum(v[1] for v in look) / len(look)
            zones = [z for z in all_zones if z.camera_id == camera]
            outcome = detect.aggregate(frames, objects, zones)
            results.append({
                **row, "duration_s": probe.duration_s, "frames": len(frames), "lighting": lighting(luma, spread),
                "luma": round(luma, 1), "spread": round(spread, 1),
                "labels": {k: v["score"] for k, v in outcome.labels.items()},
                "static": outcome.static, "ignored": outcome.ignored,
                "best": outcome.best[1].score if outcome.best else None,
            })
            if n % 10 == 0:
                print(f"  {n}/{len(clips)} clips", file=sys.stderr)
    finally:
        await detector.close()
        shutil.rmtree(scratch, ignore_errors=True)
    return {"clips": results, "settings": objects.model_dump(), "zones": len(all_zones)}


def report(data: dict[str, Any]) -> str:
    clips = [c for c in data["clips"] if "error" not in c]
    errors = [c for c in data["clips"] if "error" in c]
    lines = [
        f"Detector replay: {len(clips)} clip(s) analysed, {len(errors)} failed. "
        f"Count at {data['settings']['min_score']} x {data['settings']['min_frames']} frames or one at {data['settings']['strong_score']}; "
        f"{data['zones']} zone(s) applied.",
        "",
    ]
    by_camera: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for c in clips:
        by_camera[c["camera"]].append(c)
    for camera, items in sorted(by_camera.items()):
        counts = Counter(k for c in items for k in c["labels"])
        none = sum(1 for c in items if not c["labels"])
        lines.append(f"{camera}: {len(items)} clips")
        lines.append("  " + ", ".join([f"{k} {counts.get(k, 0)}" for k in detect.KINDS] + [f"nothing {none}"]))
        light = Counter(c["lighting"] for c in items)
        lines.append("  lighting: " + ", ".join(f"{k} {v}" for k, v in sorted(light.items())))
        for state in ("ir", "dark"):
            sub = [c for c in items if c["lighting"] == state]
            if sub:
                c2 = Counter(k for c in sub for k in c["labels"])
                lines.append(f"  in {state} frames: " + (", ".join(f"{k} {c2.get(k, 0)}" for k in detect.KINDS) or "-") + f", nothing {sum(1 for c in sub if not c['labels'])}")
        for kind in detect.KINDS:
            shown = sorted((c for c in items if kind in c["labels"]), key=lambda c: -c["labels"][kind])[:EXAMPLES]
            if shown:
                lines.append(f"  {kind} examples (score): " + "; ".join(f"{c['event'] or c['clip']} ({c['labels'][kind]:.2f}, {c['lighting']})" for c in shown))
        lines.append("")
    for c in errors[:10]:
        lines.append(f"failed: {c['clip']}: {c['error']}")
    return "\n".join(lines).rstrip() + "\n"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--share", type=Path, required=True, help="the share folder (read only)")
    parser.add_argument("--model", type=Path, default=None, help=f"model file (default: BLINK_HUB_MODELS_DIR/{YOLOX_S.name})")
    parser.add_argument("--data", type=Path, default=None, help="the hub's private folder, read only, for event ids")
    parser.add_argument("--camera", action="append", default=[], help="only this camera id (repeatable)")
    parser.add_argument("--limit", type=int, default=None, help="only the newest N clips")
    parser.add_argument("--max-frames", type=int, default=None, help="override detection.objects.max_frames")
    parser.add_argument("--json", type=Path, default=None, help="also write the per-clip results here")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    args = parser.parse_args()
    if args.model is None:
        from blink_hub.settings import Settings

        args.model = Settings().models_dir / YOLOX_S.name
    data = asyncio.run(analyse(args))
    print(report(data))
    if args.json:
        args.json.write_text(json.dumps(data, indent=1), encoding="utf-8")


if __name__ == "__main__":
    main()
