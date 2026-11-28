"""The detector's model file: which one, where from, and how it is checked.

YOLOX-S (Apache-2.0, trained on COCO) from the OpenCV model zoo, at the same commit the ``vidette``
reference project uses. The hub never downloads at run time: the Docker build fetches the file,
checks the hash and fails on a mismatch (``python -m blink_hub.models --fetch DIR``); at run time
``verify`` is the same check. Standard library only, so the build stage needs nothing installed.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import sys
import urllib.request
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class ModelSpec:
    name: str
    url: str
    sha256: str
    size: int
    license: str
    what: str


YOLOX_S = ModelSpec(
    name="object_detection_yolox_2022nov.onnx",
    url=(
        "https://github.com/opencv/opencv_zoo/raw/48b10fa505aeb51fbd127fc60a5c660040e823b7"
        "/models/object_detection_yolox/object_detection_yolox_2022nov.onnx"
    ),
    sha256="c5c2d13e59ae883e6af3b45daea64af4833a4951c92d116ec270d9ddbe998063",
    size=35_858_002,
    license="Apache-2.0",
    what="YOLOX-S object detector (COCO)",
)
DETECTOR_NAME = "yolox-s-2022nov"


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def verify(path: Path, spec: ModelSpec = YOLOX_S) -> str | None:
    """None when the file is the model; otherwise a short reason (``missing``, ``wrong_size``, ``wrong_hash``)."""
    try:
        size = path.stat().st_size
    except OSError:
        return "missing"
    if size != spec.size:
        return "wrong_size"
    try:
        return None if sha256_file(path) == spec.sha256 else "wrong_hash"
    except OSError:
        return "missing"


def fetch(folder: Path, spec: ModelSpec = YOLOX_S) -> Path:
    """Download into ``folder`` and check. Raises SystemExit on a mismatch; leaves no bad file behind."""
    folder.mkdir(parents=True, exist_ok=True)
    dest = folder / spec.name
    tmp = dest.with_name(dest.name + ".part")
    with urllib.request.urlopen(spec.url, timeout=120) as response, tmp.open("wb") as out:  # noqa: S310
        while chunk := response.read(1 << 20):
            out.write(chunk)
    problem = verify(tmp, spec)
    if problem:
        tmp.unlink(missing_ok=True)
        raise SystemExit(f"{spec.name}: downloaded file failed its check ({problem}); expected sha256 {spec.sha256}")
    os.replace(tmp, dest)
    return dest


def main() -> None:
    parser = argparse.ArgumentParser(description="Fetch or check the detector's model file")
    parser.add_argument("--fetch", type=Path, metavar="DIR", help="download into DIR and check the hash")
    parser.add_argument("--verify", type=Path, metavar="FILE", help="check an existing file")
    args = parser.parse_args()
    if args.fetch:
        print(f"fetched {fetch(args.fetch)} ({YOLOX_S.what}, {YOLOX_S.license})")
    elif args.verify:
        problem = verify(args.verify)
        print(problem or "ok")
        sys.exit(1 if problem else 0)
    else:
        parser.error("give --fetch or --verify")


if __name__ == "__main__":
    main()
