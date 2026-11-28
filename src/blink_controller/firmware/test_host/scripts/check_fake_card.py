#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-check blink_core against the hub's fake card, made of real ffmpeg-encoded MP4 files.

    python firmware/test_host/scripts/check_fake_card.py --build firmware/test_host/build --work <scratch dir>

1. hub/tools/make_fake_card.py builds a folder shaped like the Sync Module's drive, with a
   manifest saying which files a display must upload and what their CRC-32 is (computed by
   Python's zlib). The hub tool is only run, never changed.
2. bc_mkimage packs that folder into a raw disk image (MBR + exFAT, the SM2's layout).
3. bc_scan (read-only FatFs) scans the image twice on a virtual clock and lists what it would
   upload, with the CRC-32 it would send.
4. The two lists must agree exactly: same paths, sizes and CRCs; nothing the manifest says to
   skip (too small, torn, in .tmp, in blink_backup) may be listed.

Needs ffmpeg on PATH (make_fake_card.py calls it). Exit status 0 when everything agrees.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[2]                     # src/blink_controller
MAKE_FAKE_CARD = PROJECT / "hub" / "tools" / "make_fake_card.py"


def exe(build: Path, name: str) -> Path:
    for candidate in (build / f"{name}.exe", build / name):
        if candidate.is_file():
            return candidate
    sys.exit(f"{name} not found in {build}; build firmware/test_host first")


def parse_scan(text: str) -> dict[str, tuple[int, str]]:
    """The 'would upload' block of bc_scan: '  <size>  crc32 <hex>  <path>'."""
    out: dict[str, tuple[int, str]] = {}
    in_block = False
    for line in text.splitlines():
        if line.startswith("would upload"):
            in_block = True
            continue
        if in_block:
            if not line.startswith("  ") or "(nothing)" in line:
                break
            size, word, crc, path = line.split(maxsplit=3)
            if word != "crc32":
                raise ValueError(f"unexpected line: {line!r}")
            out[path] = (int(size), crc.lower())
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build", type=Path, required=True, help="the test_host build folder")
    parser.add_argument("--work", type=Path, required=True, help="a scratch folder for the card and the image")
    parser.add_argument("--end-date", default="2026-11-20", help="UTC date of the newest fake clips")
    parser.add_argument("--fs", choices=["exfat", "fat32"], default="exfat")
    args = parser.parse_args()

    card = args.work / "fakecard"
    image = args.work / f"fakecard_{args.fs}.img"
    args.work.mkdir(parents=True, exist_ok=True)

    subprocess.run([sys.executable, "-I", str(MAKE_FAKE_CARD), str(card), "--end-date", args.end_date],
                   check=True, stdout=subprocess.DEVNULL)
    manifest = json.loads((card / "manifest.json").read_text(encoding="utf-8"))
    want = {e["path"]: (e["size"], e["crc32"]) for e in manifest["clips"] if e["expect"] == "upload"}
    skip = {e["path"] for e in manifest["clips"] if e["expect"] != "upload"}

    subprocess.run([str(exe(args.build, "bc_mkimage")), str(image), "--size-mb", "128", "--fs", args.fs,
                    "--from-dir", str(card / "volume")], check=True, stdout=subprocess.DEVNULL)
    scan = subprocess.run([str(exe(args.build, "bc_scan")), str(image)], capture_output=True)
    text = scan.stdout.decode("utf-8", errors="replace")
    got = parse_scan(text)

    problems = []
    for path, (size, crc) in sorted(want.items()):
        if path not in got:
            problems.append(f"missing from the scan: {path}")
        elif got[path] != (size, crc):
            problems.append(f"differs: {path}: scan {got[path]}, manifest {(size, crc)}")
    for path in sorted(set(got) - set(want)):
        problems.append(f"{'must be skipped' if path in skip else 'unexpected'}: {path}")
    if "writes asked of the disk driver: 0" not in text:
        problems.append("the scan asked the disk driver for a write")

    print(text)
    print(f"manifest: {len(want)} to upload, {len(skip)} to skip; scan would upload {len(got)}")
    for p in problems:
        print("PROBLEM:", p)
    print("OK: the scan agrees with the manifest" if not problems else "FAILED")
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
