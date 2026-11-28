"""The object detector's process, and the hub's handle on it (N1 design 1.2).

The hub never imports OpenCV. ``WorkerDetector`` starts one long-lived child (a fresh interpreter
running this module with ``--serve``) and talks to it over its stdin and stdout: a 4-byte big-endian
length and a JSON document, one request and one answer at a time. A crash or a call that takes
longer than the timeout kills the child and fails only that call; the next call starts a new one.
When the hub dies the child's stdin closes and it exits.

``cv2`` and ``numpy`` are imported only in the child's functions below, never at module level, so
importing this module is cheap and safe anywhere.

    python -m blink_hub.detect_worker --selftest [--model FILE]    # the Docker build runs this
"""

from __future__ import annotations

import argparse
import asyncio
import json
import logging
import os
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, BinaryIO, Protocol

from .detect import COCO_KINDS, Detection
from .models import DETECTOR_NAME, YOLOX_S, verify

log = logging.getLogger(__name__)

START_TIMEOUT_S = 60.0
MAX_FRAME_BYTES = 1 << 20
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


class DetectorError(Exception):
    """A call failed. ``reason``: timeout, crashed or error."""

    def __init__(self, reason: str, detail: str = "") -> None:
        super().__init__(detail or reason)
        self.reason = reason


class DetectorUnavailable(Exception):
    """There is no detector to ask. ``reason``: no_model, bad_model or no_opencv."""

    def __init__(self, reason: str, detail: str = "") -> None:
        super().__init__(detail or reason)
        self.reason = reason


class Detector(Protocol):
    """What the detection stage needs. Tests inject a fake with the same three members."""

    name: str

    async def available(self) -> str | None:
        """None when it can be asked; otherwise why not (no_model, bad_model, no_opencv)."""

    async def detect(self, image: Path) -> list[Detection]: ...

    def describe(self) -> dict[str, Any]: ...

    async def close(self) -> None: ...


# ---- the wire --------------------------------------------------------------------------------------


def write_message(out: BinaryIO, doc: dict[str, Any]) -> None:
    data = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    out.write(struct.pack(">I", len(data)) + data)
    out.flush()


def read_message(inp: BinaryIO) -> dict[str, Any] | None:
    """The next document, or None at end of stream."""
    head = inp.read(4)
    if len(head) < 4:
        return None
    (size,) = struct.unpack(">I", head)
    if size > MAX_FRAME_BYTES:
        raise ValueError(f"message of {size} bytes")
    body = inp.read(size)
    if len(body) < size:
        return None
    return json.loads(body.decode("utf-8"))


# ---- the hub's side --------------------------------------------------------------------------------


class WorkerDetector:
    """One child process, restarted when it fails. One inference at a time."""

    name = DETECTOR_NAME

    def __init__(self, model: Path | None, *, timeout_s: float = 30.0, command: list[str] | None = None) -> None:
        self.model = model
        self.timeout_s = timeout_s
        self._command = command  # tests run a stand-in child; normally None
        self._proc: subprocess.Popen | None = None
        self._lock = asyncio.Lock()
        self._sticky: DetectorUnavailable | None = None  # no OpenCV, or a damaged model: until the hub restarts
        self.calls = 0
        self.failures = 0
        self.starts = 0
        self.restarts = 0
        self.last_ms: int | None = None
        self.last_error: str | None = None
        self.opencv: str | None = None
        self._ready = False

    # ---- availability ---------------------------------------------------------------------------

    async def available(self) -> str | None:
        """None when a detector can be asked; otherwise the reason (no_model, bad_model, no_opencv)."""
        if self._sticky is not None:
            return self._sticky.reason
        if self.model is not None and self._command is None:
            problem = await asyncio.to_thread(self._check_model)
            if problem:
                return problem
        return None

    def _check_model(self) -> str | None:
        assert self.model is not None
        if not self._ready:
            problem = verify(self.model)
            if problem == "missing":
                return "no_model"
            if problem:
                self._sticky = DetectorUnavailable("bad_model", f"{self.model.name}: {problem}")
                return "bad_model"
        return None

    def describe(self) -> dict[str, Any]:
        if self._sticky is not None:
            state, reason = "unavailable", self._sticky.reason
        elif self.model is not None and self._command is None and not self._ready and not self.model.is_file():
            state, reason = "unavailable", "no_model"
        else:
            state, reason = ("ready" if self._ready else "idle"), None
        return {
            "state": state, "reason": reason, "detector": self.name, "opencv": self.opencv,
            "calls": self.calls, "failures": self.failures, "restarts": self.restarts,
            "last_ms": self.last_ms, "last_error": self.last_error,
        }

    # ---- calls ----------------------------------------------------------------------------------

    async def detect(self, image: Path) -> list[Detection]:
        async with self._lock:
            reason = await self.available()
            if reason:
                raise DetectorUnavailable(reason)
            started = time.monotonic()
            try:
                if self._proc is None or self._proc.poll() is not None:
                    await self._start()
                answer = await self._rpc({"op": "detect", "path": str(image)}, self.timeout_s)
            except DetectorError as exc:
                self.failures += 1
                self.last_error = exc.reason
                self._kill()
                raise
            self.calls += 1
            self.last_ms = int((time.monotonic() - started) * 1000)
            if not answer.get("ok"):
                self.failures += 1
                self.last_error = str(answer.get("error", "error"))[:200]
                raise DetectorError("error", self.last_error)
            return [Detection.from_list(d) for d in answer.get("dets", [])]

    async def _start(self) -> None:
        cmd = self._command or [sys.executable, "-m", "blink_hub.detect_worker", "--serve", str(self.model)]
        self.starts += 1
        if self.starts > 1:
            self.restarts += 1
        self._ready = False
        try:
            self._proc = await asyncio.to_thread(
                lambda: subprocess.Popen(
                    cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, creationflags=_NO_WINDOW,
                )
            )
        except OSError as exc:
            raise DetectorError("crashed", f"cannot start the detector: {exc}") from None
        hello = await self._rpc(None, START_TIMEOUT_S)
        if not hello.get("ready"):
            error = str(hello.get("error", "the detector did not start"))[:300]
            self._kill()
            if hello.get("code") == "no_opencv":
                self._sticky = DetectorUnavailable("no_opencv", error)
                raise DetectorUnavailable("no_opencv", error)
            if hello.get("code") == "bad_model":
                self._sticky = DetectorUnavailable("bad_model", error)
                raise DetectorUnavailable("bad_model", error)
            if hello.get("code") == "no_model":
                raise DetectorUnavailable("no_model", error)
            raise DetectorError("crashed", error)
        self.opencv = hello.get("opencv")
        self._ready = True

    async def _rpc(self, msg: dict[str, Any] | None, timeout: float) -> dict[str, Any]:
        """Send ``msg`` (None = only listen), return the answer. A timeout or a closed pipe is a DetectorError."""
        proc = self._proc
        assert proc is not None and proc.stdin is not None and proc.stdout is not None
        stdin, stdout = proc.stdin, proc.stdout

        def blocking() -> dict[str, Any]:
            try:
                if msg is not None:
                    write_message(stdin, msg)
                answer = read_message(stdout)
            except (OSError, ValueError) as exc:
                raise DetectorError("crashed", f"the detector's pipe failed: {exc}") from None
            if answer is None:
                raise DetectorError("crashed", "the detector exited")
            return answer

        loop = asyncio.get_running_loop()
        future = loop.run_in_executor(None, blocking)
        try:
            return await asyncio.wait_for(future, timeout)
        except asyncio.TimeoutError:
            self._kill()  # unblocks the thread that is waiting on the pipe
            raise DetectorError("timeout", f"no answer within {timeout:g} s") from None

    def _kill(self) -> None:
        proc, self._proc = self._proc, None
        self._ready = False
        if proc is None:
            return
        try:
            proc.kill()
        except OSError:
            pass
        for pipe in (proc.stdin, proc.stdout):
            try:
                if pipe is not None:
                    pipe.close()
            except OSError:
                pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            log.warning("detector: the child did not exit after being killed")

    async def close(self) -> None:
        proc = self._proc
        if proc is not None and proc.poll() is None and proc.stdin is not None:
            try:
                write_message(proc.stdin, {"op": "quit"})
            except OSError:
                pass
        await asyncio.to_thread(self._kill)


# ---- the child's side ------------------------------------------------------------------------------


class _Yolox:
    """YOLOX-S through OpenCV's DNN module (the decoding follows the ``vidette`` reference)."""

    SIZE = 640
    STRIDES = (8, 16, 32)

    def __init__(self, model: Path, *, threads: int = 2, floor: float = 0.2) -> None:
        import cv2
        import numpy as np

        self.cv2, self.np = cv2, np
        cv2.setNumThreads(max(1, threads))
        self.floor = floor
        self.net = cv2.dnn.readNet(str(model))
        grids, strides = [], []
        for stride in self.STRIDES:
            n = self.SIZE // stride
            xv, yv = np.meshgrid(np.arange(n), np.arange(n))
            grid = np.stack((xv, yv), 2).reshape(-1, 2)
            grids.append(grid)
            strides.append(np.full((grid.shape[0], 1), stride))
        self.grids = np.concatenate(grids, 0)
        self.strides = np.concatenate(strides, 0)

    def detect_file(self, path: Path) -> list[list[Any]]:
        cv2, np = self.cv2, self.np
        bgr = cv2.imdecode(np.fromfile(str(path), dtype=np.uint8), cv2.IMREAD_COLOR)
        if bgr is None:
            raise ValueError(f"cannot decode {path.name}")
        height, width = bgr.shape[:2]
        ratio = min(self.SIZE / height, self.SIZE / width)
        rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)
        padded = np.full((self.SIZE, self.SIZE, 3), 114.0, dtype=np.float32)
        h, w = int(height * ratio), int(width * ratio)
        padded[:h, :w] = cv2.resize(rgb, (w, h)).astype(np.float32)
        blob = np.transpose(padded, (2, 0, 1))[np.newaxis]
        self.net.setInput(blob)
        out = self.net.forward(self.net.getUnconnectedOutLayersNames())[0][0].copy()
        out[:, :2] = (out[:, :2] + self.grids) * self.strides
        out[:, 2:4] = np.exp(out[:, 2:4]) * self.strides
        boxes = out[:, :4].copy()
        boxes[:, 0] -= boxes[:, 2] / 2
        boxes[:, 1] -= boxes[:, 3] / 2
        scores = out[:, 4:5] * out[:, 5:]
        best = scores.max(axis=1)
        classes = scores.argmax(axis=1)
        wanted = np.isin(classes, list(COCO_KINDS)) & (best >= self.floor)
        if not wanted.any():
            return []
        boxes, best, classes = boxes[wanted], best[wanted], classes[wanted]
        keep = cv2.dnn.NMSBoxesBatched(boxes.tolist(), best.tolist(), classes.tolist(), self.floor, 0.5)
        found: list[Detection] = []
        for index in np.array(keep).reshape(-1):
            x, y, bw, bh = (float(v) / ratio for v in boxes[index])
            kind, label = COCO_KINDS[int(classes[index])]
            box = (max(0.0, x / width), max(0.0, y / height), min(1.0, bw / width), min(1.0, bh / height))
            found.append(Detection(kind, label, float(best[index]), box))
        found.sort(key=lambda d: -d.score)
        return [d.as_list() for d in found]


def _load(model: Path) -> tuple[_Yolox | None, dict[str, Any]]:
    """The detector and the first message to send, or (None, an explanation)."""
    try:
        import cv2
    except ImportError as exc:
        return None, {"ready": False, "code": "no_opencv", "error": f"OpenCV is not installed: {exc}"}
    problem = verify(model)
    if problem:
        return None, {"ready": False, "code": "no_model" if problem == "missing" else "bad_model", "error": f"{model.name}: {problem}"}
    try:
        return _Yolox(model), {"ready": True, "name": DETECTOR_NAME, "opencv": cv2.__version__}
    except Exception as exc:  # cv2.error and friends
        return None, {"ready": False, "code": "bad_model", "error": f"OpenCV cannot load {model.name}: {exc}"[:300]}


def serve(model: Path) -> int:
    # The protocol owns the real stdout; anything a library prints goes to stderr instead.
    out = os.fdopen(os.dup(1), "wb")
    os.dup2(2, 1)
    inp = sys.stdin.buffer
    detector, hello = _load(model)
    write_message(out, hello)
    if detector is None:
        return 3
    while True:
        try:
            msg = read_message(inp)
        except ValueError:
            return 4
        if msg is None or msg.get("op") == "quit":
            return 0
        try:
            write_message(out, {"ok": True, "dets": detector.detect_file(Path(msg["path"]))})
        except Exception as exc:
            write_message(out, {"ok": False, "error": f"{type(exc).__name__}: {exc}"[:300]})


def selftest(model: Path) -> int:
    """Prove OpenCV and the model load and run (the Docker build runs this)."""
    detector, hello = _load(model)
    if detector is None:
        print(f"selftest failed: {hello['error']}", file=sys.stderr)
        return 1
    import tempfile

    cv2, np = detector.cv2, detector.np
    image = np.full((360, 640, 3), 90, dtype=np.uint8)
    cv2.rectangle(image, (200, 80), (320, 340), (40, 120, 200), -1)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "probe.jpg"
        ok, data = cv2.imencode(".jpg", image)
        if not ok:
            print("selftest failed: cannot encode the probe picture", file=sys.stderr)
            return 1
        path.write_bytes(data.tobytes())
        started = time.monotonic()
        dets = detector.detect_file(path)
    print(f"selftest ok: {DETECTOR_NAME}, OpenCV {hello['opencv']}, {len(dets)} detection(s) in the probe, "
          f"{(time.monotonic() - started) * 1000:.0f} ms")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description="The hub's object detector process")
    parser.add_argument("--serve", type=Path, metavar="MODEL", help="answer requests on stdin/stdout")
    parser.add_argument("--selftest", action="store_true", help="load the model and run one picture")
    parser.add_argument("--model", type=Path, help="model file for --selftest (default: BLINK_HUB_MODELS_DIR)")
    args = parser.parse_args()
    if args.serve:
        sys.exit(serve(args.serve))
    if args.selftest:
        model = args.model
        if model is None:
            from .settings import Settings

            model = Settings().models_dir / YOLOX_S.name
        sys.exit(selftest(model))
    parser.error("give --serve or --selftest")


if __name__ == "__main__":
    main()
