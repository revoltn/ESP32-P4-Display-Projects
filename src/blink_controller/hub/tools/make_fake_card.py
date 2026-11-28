#!/usr/bin/env python3
"""Build a folder tree shaped like the Sync Module 2's USB drive, for testing without hardware.

    uv run python tools/make_fake_card.py _card

creates

    _card/manifest.json                      what was made and what a display should do with it
    _card/volume/                            the "card": point sim_display.py at this
        blink/
            .tmp/<id>.mp4                    a recording in progress (no moov yet): never uploaded
            YY-MM/YY-MM-DD/HH-MM-SS_<camera>_<seq>.mp4      layout A (seen on real drives)
            YY-MM/DD-HH-MM-SS_<Camera>_<cameraID>.mp4       layout B (Blink's support page)
        blink_backup/YY-MM/YY-MM-DD/...      the daily backup a paid plan writes: ignored

Clips are small synthetic H.264 + AAC MP4 files made by ffmpeg (a moving test pattern and a tone),
a few hundred kB each. Times in the paths are UTC, as on a real drive. The set includes:

- a clip at 14:30:00 UTC, which belongs to the next day in Australia/Brisbane;
- two clips from the same camera in the same second (sequence 001 and 002);
- a camera name containing an underscore;
- a clip under 64 KiB and a truncated clip in a dated folder, which a display must not upload.

By default the newest clips are dated today (UTC) so that a hub's retention does not prune them.
"""

from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
import zlib
from dataclasses import dataclass
from datetime import date, datetime, time, timedelta, timezone
from pathlib import Path

CAMERAS = {
    # name on the drive: (hue shift, tone Hz, layout-B camera id)
    "Front": (0, 440, "100101"),
    "Back_Yard": (90, 554, "100102"),
    "Side": (180, 659, "100103"),
    "Doorbell": (270, 880, "100104"),
}

MIN_CLIP_BYTES = 64 * 1024


@dataclass
class Spec:
    layout: str  # "A" or "B"
    day_offset: int  # days before the end date
    clock: str  # HH:MM:SS, UTC
    camera: str
    seq: int = 1
    seconds: float = 4.0
    kind: str = "clip"  # clip | small | truncated


# (layout, days before the end date, UTC time, camera, sequence, length)
CLIPS = [
    Spec("A", 2, "03:15:20", "Front", 1, 4.0),
    Spec("A", 2, "08:00:00", "Doorbell", 1, 5.0),
    Spec("A", 2, "21:05:10", "Back_Yard", 1, 3.0),
    Spec("A", 1, "14:30:00", "Front", 1, 4.0),  # 00:30 the next day in Brisbane
    Spec("A", 1, "14:30:00", "Front", 2, 3.0),  # same camera, same second
    Spec("A", 1, "14:30:00", "Side", 1, 4.0),
    Spec("A", 0, "00:10:05", "Doorbell", 1, 6.0),
    Spec("A", 0, "00:20:30", "Back_Yard", 1, 4.0),
    Spec("B", 3, "10:11:12", "Front", 1, 4.0),
    Spec("B", 3, "23:59:58", "Side", 1, 3.0),
    Spec("A", 0, "01:00:00", "Side", 1, 1.0, "small"),
    Spec("A", 0, "02:00:00", "Front", 1, 4.0, "truncated"),
]


def run_ffmpeg(ffmpeg: str, out: Path, camera: str, seconds: float, *, small: bool = False, variant: int = 0) -> None:
    """One synthetic clip. ``variant`` makes every clip's picture and sound differ, as real clips do."""
    hue, tone, _ = CAMERAS[camera]
    hue, tone = hue + 11 * variant, tone + 13 * variant
    size, rate, bitrate = ("160x90", 5, "20k") if small else ("640x360", 15, "700k")
    cmd = [
        ffmpeg, "-v", "error", "-nostdin", "-y",
        "-f", "lavfi", "-i", f"testsrc2=size={size}:rate={rate}:duration={seconds}",
        "-f", "lavfi", "-i", f"sine=frequency={tone}:sample_rate=16000:duration={seconds}",
        "-vf", f"hue=h={hue}",
        "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-g", str(rate), "-b:v", bitrate,
        "-c:a", "aac", "-b:a", "24k", "-ac", "1", "-shortest", "-metadata", f"comment=fake clip {variant}", str(out),
    ]
    out.parent.mkdir(parents=True, exist_ok=True)
    done = subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL)
    if done.returncode != 0:
        sys.exit(f"ffmpeg failed for {out.name}:\n{done.stderr.decode('utf-8', 'replace')}")


def rel_path(spec: Spec, when: datetime, root: str = "blink") -> str:
    month = f"{when:%y-%m}"
    if spec.layout == "A":
        return f"{root}/{month}/{when:%y-%m-%d}/{when:%H-%M-%S}_{spec.camera}_{spec.seq:03d}.mp4"
    return f"{root}/{month}/{when:%d-%H-%M-%S}_{spec.camera.replace('_', '')}_{CAMERAS[spec.camera][2]}.mp4"


def build(out_dir: Path, *, end_date: date, layout: str, ffmpeg: str, serial: str, quiet: bool = False) -> dict:
    volume = out_dir / "volume"
    if volume.exists():
        shutil.rmtree(volume)
    (volume / "blink" / ".tmp").mkdir(parents=True)
    (volume / "blink_backup").mkdir()

    def say(text: str) -> None:
        if not quiet:
            print(text, file=sys.stderr)

    entries = []
    for variant, spec in enumerate(CLIPS):
        if layout != "both" and spec.layout.lower() != layout:
            continue
        when = datetime.combine(end_date - timedelta(days=spec.day_offset), time.fromisoformat(spec.clock), tzinfo=timezone.utc)
        rel = rel_path(spec, when)
        path = volume / rel
        run_ffmpeg(ffmpeg, path, spec.camera, spec.seconds, small=spec.kind == "small", variant=variant)
        expect, reason = "upload", ""
        if spec.kind == "truncated":
            data = path.read_bytes()
            path.write_bytes(data[: max(MIN_CLIP_BYTES + 4096, len(data) * 2 // 3)])  # the moov box is at the end: gone
            expect, reason = "skip", "not_whole_mp4"
        elif spec.kind == "small":
            expect, reason = "skip", "too_small"
        size = path.stat().st_size
        if spec.kind == "clip" and size < MIN_CLIP_BYTES:
            sys.exit(f"{rel} came out at {size} bytes, under the 64 KiB readiness floor; raise the bitrate")
        entries.append({
            "path": rel, "size": size, "crc32": f"{zlib.crc32(path.read_bytes()) & 0xFFFFFFFF:08x}",
            "layout": spec.layout, "camera": spec.camera, "utc": when.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "seconds": spec.seconds, "expect": expect, "reason": reason,
        })
        say(f"  {rel}  {size} bytes  [{expect}{' ' + reason if reason else ''}]")

    # A recording in progress: the Sync Module writes into .tmp and renames when the file is whole.
    tmp_src = volume / "blink" / ".tmp" / "_whole.mp4"
    run_ffmpeg(ffmpeg, tmp_src, "Front", 4.0, variant=90)
    in_progress = volume / "blink" / ".tmp" / "8f3a2b1c.mp4"
    in_progress.write_bytes(tmp_src.read_bytes()[:150_000])
    tmp_src.unlink()
    entries.append({"path": "blink/.tmp/8f3a2b1c.mp4", "size": in_progress.stat().st_size, "expect": "skip", "reason": "in_progress"})
    say("  blink/.tmp/8f3a2b1c.mp4  (in progress)  [skip in_progress]")

    # The daily backup folder: same naming, not archived by default.
    when = datetime.combine(end_date - timedelta(days=1), time(4, 0, 0), tzinfo=timezone.utc)
    backup_rel = rel_path(Spec("A", 1, "04:00:00", "Front"), when, root="blink_backup")
    run_ffmpeg(ffmpeg, volume / backup_rel, "Front", 3.0, variant=91)
    entries.append({"path": backup_rel, "size": (volume / backup_rel).stat().st_size, "expect": "skip", "reason": "backup_folder"})
    say(f"  {backup_rel}  [skip backup_folder]")

    manifest = {
        "volume_serial": serial,
        "end_date_utc": end_date.isoformat(),
        "cameras": list(CAMERAS),
        "clips": entries,
        "expect_uploads": sum(1 for e in entries if e["expect"] == "upload"),
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("out", type=Path, help="folder to create (its volume/ subfolder is replaced)")
    parser.add_argument("--end-date", type=date.fromisoformat, default=None, help="UTC date of the newest clips (default: today)")
    parser.add_argument("--layout", choices=["a", "b", "both"], default="both")
    parser.add_argument("--serial", default="FAKE-0001", help="volume serial written to the manifest")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    args = parser.parse_args()

    end = args.end_date or datetime.now(timezone.utc).date()
    args.out.mkdir(parents=True, exist_ok=True)
    manifest = build(args.out, end_date=end, layout=args.layout, ffmpeg=args.ffmpeg, serial=args.serial)
    print(f"{manifest['expect_uploads']} clips to upload, {len(manifest['clips']) - manifest['expect_uploads']} files a display must skip")
    print(f"card: {args.out / 'volume'}   manifest: {args.out / 'manifest.json'}   volume serial: {args.serial}")


if __name__ == "__main__":
    main()
