"""The real model through the real child process. Skipped when the model file is not at hand.

Give the file with BLINK_HUB_TEST_MODEL=/path/object_detection_yolox_2022nov.onnx, or run where
BLINK_HUB_MODELS_DIR (default /app/models) holds it, as in the Docker image.
"""

from __future__ import annotations

import io
import os
import subprocess
import sys
from pathlib import Path

import pytest
from PIL import Image, ImageDraw

from blink_hub import models
from blink_hub.detect_worker import WorkerDetector
from blink_hub.settings import Settings


def model_path() -> Path | None:
    path = Path(os.environ.get("BLINK_HUB_TEST_MODEL") or Settings().models_dir / models.YOLOX_S.name)
    return path if path.is_file() else None


pytestmark = pytest.mark.skipif(model_path() is None, reason="the detector's model file is not available")


def picture(tmp_path: Path) -> Path:
    im = Image.new("RGB", (640, 360), (90, 100, 110))
    ImageDraw.Draw(im).rectangle((250, 100, 330, 320), fill=(40, 120, 200))
    path = tmp_path / "frame.jpg"
    im.save(path, "JPEG")
    return path


def test_the_model_file_is_the_pinned_one():
    assert models.verify(model_path()) is None


async def test_the_real_detector_answers_and_survives_several_calls(tmp_path):
    detector = WorkerDetector(model_path(), timeout_s=60)
    try:
        assert await detector.available() is None
        for _ in range(3):
            dets = await detector.detect(picture(tmp_path))
            assert isinstance(dets, list) and all(d.kind in ("person", "vehicle", "animal") and 0.2 <= d.score <= 1.0 for d in dets)
        assert detector.describe()["state"] == "ready" and detector.describe()["opencv"]
        with pytest.raises(Exception) as err:  # a picture that cannot be read fails that call and nothing else
            await detector.detect(tmp_path / "missing.jpg")
        assert getattr(err.value, "reason", "") == "error"
        assert await detector.detect(picture(tmp_path)) is not None
    finally:
        await detector.close()


def test_the_selftest_the_docker_build_runs_passes():
    done = subprocess.run([sys.executable, "-m", "blink_hub.detect_worker", "--selftest", "--model", str(model_path())],
                          capture_output=True, text=True, timeout=120)
    assert done.returncode == 0 and "selftest ok" in done.stdout
