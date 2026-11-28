#!/usr/bin/env python3
# /// script
# requires-python = ">=3.11"
# dependencies = [
#     "websockets>=13,<17",
#     "pillow>=10.1",
# ]
# ///
# SPDX-License-Identifier: MIT
"""PC-side sender for spike S4 (JPEG into the rotated panel).

Stands in for the hub's live-video leg (technical_approach_v01.md 3.8 and 4):

  * serves one WebSocket, by default ws://0.0.0.0:8765/api/v1/live/s4/video
  * produces JPEG frames that are already rotated to the panel's native portrait
    orientation: exactly 800 x 1120, baseline sequential, 8-bit, YCbCr 4:2:0,
    Huffman tables in every frame, no restart interval, no EXIF
  * each frame is one binary message: 16-byte little-endian header
        'B','J', ver u8 (=1), flags u8 (=0), seq u32, pts_ms u32, w u16, h u16
    followed by the JPEG
  * credit rule: a frame is sent only while fewer than two are unacknowledged;
    a newer frame replaces the one that is waiting
  * the device answers every frame with the text message {"ack":seq,"dec_ms":n}

Run (uv resolves the two dependencies on first use):

    uv run send_mjpeg.py                          # test card, quality 60, 15 fps
    uv run send_mjpeg.py --quality 70 --fps 25
    uv run send_mjpeg.py --source clip.mp4        # any file ffmpeg can read
    uv run send_mjpeg.py --pattern flash          # tearing test
    uv run send_mjpeg.py --clock                  # also show a millisecond clock window
    uv run send_mjpeg.py --dump-frame card.jpg    # write one frame and exit

Spike-only extensions of the contract (see the spike README, "Deviations"):
  device -> sender  {"t":"hello","w":800,"h":1120,"rot":90,"q":60,"fps":15}
  device -> sender  {"t":"set","q":50,"fps":20}
  device -> sender  {"t":"stat", ...}            copied to device_stats.jsonl
  the ack may carry "drop":1 or "err":"..." for a frame that was not shown
"""
from __future__ import annotations

import argparse
import asyncio
import csv
import datetime as dt
import http
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

PANEL_W, PANEL_H = 800, 1120  # what goes on the wire (portrait, panel rows)
LAND_W, LAND_H = 1120, 800  # what a person sees (landscape video area)
HEADER = struct.Struct("<2sBBIIHH")  # 16 bytes
PROTO_VER = 1
JPEG_HARD_CAP = 256 * 1024  # contract: hard cap per frame
JPEG_TARGET = 120 * 1024  # contract: target per frame
ALLOWED_Q = (50, 55, 60, 65, 70)
FPS_MIN, FPS_MAX = 1, 25
ACK_TIMEOUT_S = 10.0  # contract 4.2: acknowledgements double as keepalive
DEFAULT_PATH = "/api/v1/live/s4/video"
# logs go next to the spike (that folder's .gitignore keeps them out of the repository)
DEFAULT_LOG_DIR = str(Path(__file__).resolve().parent.parent / "s4_mjpeg" / "logs")


# --------------------------------------------------------------------------- fonts


def _font(size: int) -> ImageFont.ImageFont:
    for name in ("arialbd.ttf", "DejaVuSans-Bold.ttf", "arial.ttf", "DejaVuSans.ttf"):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            continue
    return ImageFont.load_default(size)


# --------------------------------------------------------------------------- frame sources


class PatternSource:
    """Synthetic picture, drawn in landscape (1120 x 800) as a person will see it.

    card   corner markers TL/TR/BL/BR (each a different colour, to confirm the
           rotation), colour bars, a grey ramp, a big frame counter and the
           wall-clock time with milliseconds. Two moving marks, each in a lane
           of its own so that they never cover the digits:
             - a full-width horizontal bar that moves up and down (y 216-279).
               One panel row is one landscape column, so a torn frame shows as
               a step in this bar at the column where the tear is;
             - a small block that moves sideways (y 640-689): pacing and judder.
    flash  as card, but the background alternates between two greys every
           frame; a torn frame shows as a vertical edge. Moderate contrast on
           purpose.
    sweep  only the moving marks and the counter on black: the smallest JPEG.
    """

    CORNER = 100
    CORNERS = {  # name: (colour, top-left)
        "TL": ((255, 0, 0), (0, 0)),
        "TR": ((0, 255, 0), (LAND_W - 100, 0)),
        "BL": ((0, 0, 255), (0, LAND_H - 100)),
        "BR": ((255, 255, 0), (LAND_W - 100, LAND_H - 100)),
    }
    TEAR_LANE = (216, 279)  # y range of the horizontal bar
    PACE_LANE = (640, 689)  # y range of the sideways block

    def __init__(self, pattern: str = "card") -> None:
        self.pattern = pattern
        self.f_big = _font(230)
        self.f_mid = _font(84)
        self.f_small = _font(30)
        self.bg = {v: self._background(v) for v in ((16,) if pattern != "flash" else (96, 176))}

    def _background(self, grey: int) -> Image.Image:
        img = Image.new("RGB", (LAND_W, LAND_H), (grey, grey, grey))
        if self.pattern == "sweep":
            return img
        d = ImageDraw.Draw(img)
        c = self.CORNER
        for name, (colour, (x, y)) in self.CORNERS.items():
            d.rectangle([x, y, x + c - 1, y + c - 1], fill=colour)
            d.text((x + c // 2, y + c // 2), name, font=self.f_small, fill=(0, 0, 0), anchor="mm")
        d.text((LAND_W // 2, 50), "TOP", font=self.f_mid, fill=(255, 255, 255), anchor="mm")
        bars = [(255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
                (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0)]
        bw = LAND_W // len(bars)
        for i, col in enumerate(bars):
            d.rectangle([i * bw, 110, (i + 1) * bw - 1, 209], fill=col)
        for x in range(LAND_W):  # grey ramp, black on the left
            v = x * 255 // (LAND_W - 1)
            d.line([x, 574, x, 633], fill=(v, v, v))
        for i in range(0, 160, 2):  # fine lines: sharpness and chroma bleed
            d.line([130 + i, 710, 130 + i, 789], fill=(255, 255, 255))
        d.text((LAND_W // 2 + 80, 750), "S4 test card 1120x800, sent rotated as 800x1120",
               font=self.f_small, fill=(210, 210, 210), anchor="mm")
        return img

    def render(self, seq: int, quality: int, fps: float) -> Image.Image:
        key = (176 if seq % 2 else 96) if self.pattern == "flash" else 16
        img = self.bg[key].copy()
        d = ImageDraw.Draw(img)
        y0, y1 = self.TEAR_LANE
        span = (y1 - y0 + 1) - 14
        y = (seq * 8) % (2 * span)
        y = y0 + (y if y < span else 2 * span - y)
        d.rectangle([0, y, LAND_W - 1, y + 13], fill=(255, 128, 0))
        p0, p1 = self.PACE_LANE
        x = (seq * 16) % LAND_W
        d.rectangle([x, p0, min(x + 15, LAND_W - 1), p1], fill=(0, 200, 255))
        now = dt.datetime.now()
        stamp = now.strftime("%H:%M:%S.") + f"{now.microsecond // 1000:03d}"
        d.rectangle([0, 286, LAND_W - 1, 566], fill=(0, 0, 0))
        d.text((LAND_W // 2, 385), f"{seq % 1000000:06d}", font=self.f_big,
               fill=(255, 255, 255), anchor="mm")
        d.text((LAND_W // 2, 515), stamp, font=self.f_mid, fill=(255, 255, 0), anchor="mm")
        d.text((12, 292), f"q{quality} {fps:g} fps", font=self.f_small, fill=(150, 150, 150))
        return img


class FfmpegSource:
    """Any video file, scaled into 1120 x 800 by ffmpeg and read as raw RGB.

    The JPEG is still encoded here (not by ffmpeg) so that the quality number
    means the same thing for both sources and the overlay can be burnt in.
    """

    def __init__(self, path: str, fit: str, overlay_on: bool) -> None:
        exe = shutil.which("ffmpeg")
        if not exe:
            raise SystemExit("ffmpeg not found on PATH")
        if not Path(path).exists():
            raise SystemExit(f"no such file: {path}")
        if fit == "cover":
            vf = (f"fps={FPS_MAX},scale={LAND_W}:{LAND_H}:force_original_aspect_ratio=increase,"
                  f"crop={LAND_W}:{LAND_H}")
        else:
            vf = (f"fps={FPS_MAX},scale={LAND_W}:{LAND_H}:force_original_aspect_ratio=decrease,"
                  f"pad={LAND_W}:{LAND_H}:(ow-iw)/2:(oh-ih)/2:black")
        cmd = [exe, "-hide_banner", "-loglevel", "error", "-re", "-stream_loop", "-1",
               "-i", path, "-an", "-vf", vf, "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL)
        self.overlay_on = overlay_on
        self.f_stamp = _font(44)
        self._size = LAND_W * LAND_H * 3
        self._latest: bytes | None = None
        self._lock = threading.Lock()
        self._have = threading.Event()
        self._stop = False
        self.frames_read = 0
        threading.Thread(target=self._reader, name="ffmpeg-reader", daemon=True).start()

    def _reader(self) -> None:
        out = self.proc.stdout
        assert out is not None
        while not self._stop:
            buf = bytearray(self._size)
            view = memoryview(buf)
            got = 0
            while got < self._size:
                n = out.readinto(view[got:])
                if not n:
                    self._stop = True
                    self._have.set()
                    return
                got += n
            with self._lock:
                self._latest = bytes(buf)
            self.frames_read += 1
            self._have.set()

    def render(self, seq: int, quality: int, fps: float) -> Image.Image:
        if not self._have.wait(timeout=10) or self._latest is None:
            raise RuntimeError("ffmpeg produced no picture (check the file and the ffmpeg error above)")
        with self._lock:
            raw = self._latest
        img = Image.frombuffer("RGB", (LAND_W, LAND_H), raw, "raw", "RGB", 0, 1).copy()
        if self.overlay_on:
            d = ImageDraw.Draw(img)
            now = dt.datetime.now()
            stamp = now.strftime("%H:%M:%S.") + f"{now.microsecond // 1000:03d}"
            d.rectangle([0, 0, 520, 60], fill=(0, 0, 0))
            d.text((8, 4), f"{seq % 1000000:06d}  {stamp}", font=self.f_stamp, fill=(255, 255, 0))
        return img

    def close(self) -> None:
        self._stop = True
        try:
            self.proc.kill()
        except OSError:
            pass


def encode(img_landscape: Image.Image, rot: int, quality: int) -> tuple[bytes, int]:
    """Rotate to the panel's orientation and encode. Returns (jpeg, quality actually used).

    rot is the device's LVGL rotation: 90 means the picture is turned 90 degrees
    counter-clockwise, 270 means 90 degrees clockwise (see README, "Rotation").
    """
    if rot == 90:
        img = img_landscape.transpose(Image.Transpose.ROTATE_90)
    elif rot == 270:
        img = img_landscape.transpose(Image.Transpose.ROTATE_270)
    else:
        raise ValueError("rot must be 90 or 270")
    assert img.size == (PANEL_W, PANEL_H), img.size
    q = quality
    while True:
        buf = io.BytesIO()
        # Baseline sequential, 4:2:0, standard Huffman tables written into every file,
        # no restart markers, no EXIF (Pillow only writes the JFIF APP0 segment).
        img.save(buf, format="JPEG", quality=q, subsampling="4:2:0",
                 progressive=False, optimize=False)
        data = buf.getvalue()
        if len(data) <= JPEG_HARD_CAP or q <= 20:
            return data, q
        q -= 10  # hard cap: never put a frame above 256 KB on the wire


# --------------------------------------------------------------------------- one live session


@dataclass
class Frame:
    seq: int
    pts_ms: int
    jpeg: bytes
    quality: int
    t_made: float


@dataclass
class Sent:
    frame: Frame
    t_send: float
    t_flushed: float = 0.0
    unacked_at_send: int = 0


@dataclass
class Totals:
    produced: int = 0
    sent: int = 0
    acked: int = 0
    replaced: int = 0
    dev_drop: int = 0
    dev_err: int = 0
    bytes_sent: int = 0
    rtts: list[float] = field(default_factory=list)
    max_unacked: int = 0


class Session:
    def __init__(self, ws, args: argparse.Namespace, source, log_dir: Path | None) -> None:
        self.ws = ws
        self.args = args
        self.source = source
        self.loop = asyncio.get_running_loop()
        self.quality = args.quality
        self.fps = float(args.fps)
        self.rot = args.rot
        self.credit = args.credit
        self.t0 = time.perf_counter()
        self.t0_wall = dt.datetime.now()
        self.waiting: Frame | None = None
        self.unacked: dict[int, Sent] = {}
        self.cond = asyncio.Condition()
        self.tot = Totals()
        self.win = Totals()
        self.stop = threading.Event()
        self.seq = 0
        self.error: str | None = None
        self.csv = None
        self.csv_file = None
        self.stats_file = None
        if log_dir is not None:
            stamp = self.t0_wall.strftime("%Y%m%d_%H%M%S")
            self.csv_file = open(log_dir / f"s4_frames_{stamp}.csv", "w", newline="", encoding="utf-8")
            self.csv = csv.writer(self.csv_file)
            self.csv.writerow(["seq", "pts_ms", "bytes", "quality", "status", "t_send_ms",
                               "t_flushed_ms", "t_ack_ms", "rtt_ms", "dec_ms", "unacked_at_send"])
            self.stats_file = open(log_dir / f"s4_device_stats_{stamp}.jsonl", "w", encoding="utf-8")
            print(f"  logging to {self.csv_file.name}")

    def ms(self, t: float) -> float:
        return round((t - self.t0) * 1000.0, 1)

    # -- producer: its own thread, because time.sleep() is accurate to under a
    # millisecond on Windows while asyncio's timer is not.
    def _producer(self) -> None:
        next_t = time.perf_counter()
        while not self.stop.is_set():
            now = time.perf_counter()
            if now < next_t:
                time.sleep(min(next_t - now, 0.05))
                continue
            period = 1.0 / self.fps
            next_t = next_t + period if now - next_t < period else now + period
            self.seq += 1
            seq = self.seq
            try:
                t_made = time.perf_counter()
                img = self.source.render(seq, self.quality, self.fps)
                jpeg, q_used = encode(img, self.rot, self.quality)
            except Exception as exc:  # noqa: BLE001 - report and end the session
                self.error = f"frame source failed: {exc}"
                self.loop.call_soon_threadsafe(self._wake)
                return
            frame = Frame(seq, int((t_made - self.t0) * 1000) & 0xFFFFFFFF, jpeg, q_used, t_made)
            self.loop.call_soon_threadsafe(self._offer, frame)
            if self.args.max_frames and seq >= self.args.max_frames:
                return

    def _wake(self) -> None:
        asyncio.ensure_future(self._notify())

    async def _notify(self) -> None:
        async with self.cond:
            self.cond.notify_all()

    def _offer(self, frame: Frame) -> None:
        self.tot.produced += 1
        self.win.produced += 1
        if self.waiting is not None:  # credit exhausted: newest wins
            old = self.waiting
            self.tot.replaced += 1
            self.win.replaced += 1
            self._row(old, "replaced")
        self.waiting = frame
        self._wake()

    def _row(self, f: Frame, status: str, s: Sent | None = None, t_ack: float | None = None,
             rtt: float | None = None, dec_ms: object = None) -> None:
        if self.csv is None:
            return
        self.csv.writerow([f.seq, f.pts_ms, len(f.jpeg), f.quality, status,
                           self.ms(s.t_send) if s else "", self.ms(s.t_flushed) if s else "",
                           self.ms(t_ack) if t_ack else "", f"{rtt:.1f}" if rtt is not None else "",
                           dec_ms if dec_ms is not None else "", s.unacked_at_send if s else ""])

    async def _sender(self) -> None:
        while True:
            async with self.cond:
                await self.cond.wait_for(
                    lambda: self.error is not None
                    or (self.waiting is not None and len(self.unacked) < self.credit))
                if self.error is not None:
                    return
                frame, self.waiting = self.waiting, None
            assert frame is not None
            if len(frame.jpeg) > JPEG_HARD_CAP:
                self.error = f"frame {frame.seq} is {len(frame.jpeg)} bytes, above the 256 KB cap"
                return
            rec = Sent(frame, time.perf_counter(), unacked_at_send=len(self.unacked))
            self.unacked[frame.seq] = rec  # before the await: the credit rule counts it at once
            self.tot.max_unacked = max(self.tot.max_unacked, len(self.unacked))
            head = HEADER.pack(b"BJ", PROTO_VER, 0, frame.seq & 0xFFFFFFFF, frame.pts_ms,
                               PANEL_W, PANEL_H)
            await self.ws.send(head + frame.jpeg)
            rec.t_flushed = time.perf_counter()
            self.tot.sent += 1
            self.win.sent += 1
            self.tot.bytes_sent += len(frame.jpeg)
            self.win.bytes_sent += len(frame.jpeg)

    async def _receiver(self) -> None:
        async for msg in self.ws:
            t = time.perf_counter()
            if isinstance(msg, bytes):
                print("  ! unexpected binary message from the device, ignored")
                continue
            try:
                obj = json.loads(msg)
            except json.JSONDecodeError:
                print(f"  ! not JSON: {msg[:80]!r}")
                continue
            if "ack" in obj:
                rec = self.unacked.pop(int(obj["ack"]), None)
                if rec is None:
                    print(f"  ! ack for unknown frame {obj['ack']}")
                    continue
                rtt = (t - rec.t_send) * 1000.0
                status = "ok"
                if obj.get("drop"):
                    status = "dev_drop"
                    self.tot.dev_drop += 1
                    self.win.dev_drop += 1
                elif obj.get("err"):
                    status = f"dev_err:{obj['err']}"
                    self.tot.dev_err += 1
                    self.win.dev_err += 1
                self.tot.acked += 1
                self.win.acked += 1
                self.tot.rtts.append(rtt)
                self.win.rtts.append(rtt)
                self._row(rec.frame, status, rec, t, rtt, obj.get("dec_ms"))
                await self._notify()
            elif obj.get("t") in ("hello", "set"):
                self._apply(obj)
            elif obj.get("t") == "stat":
                if self.stats_file is not None:
                    obj["pc_ms"] = self.ms(t)
                    self.stats_file.write(json.dumps(obj) + "\n")
                    self.stats_file.flush()
                if self.args.verbose:
                    print(f"  dev {msg}")
            else:
                print(f"  ? {msg[:120]}")

    def _apply(self, obj: dict) -> None:
        changed = []
        if "q" in obj:
            q = int(obj["q"])
            if q in ALLOWED_Q:
                self.quality = q
                changed.append(f"quality {q}")
            else:
                print(f"  ! device asked for quality {q}; allowed: {ALLOWED_Q}")
        if "fps" in obj:
            f = float(obj["fps"])
            if FPS_MIN <= f <= FPS_MAX:
                self.fps = f
                changed.append(f"{f:g} fps")
            else:
                print(f"  ! device asked for {f} fps; allowed: {FPS_MIN}-{FPS_MAX}")
        if "rot" in obj and int(obj["rot"]) in (90, 270) and not self.args.rot_forced:
            self.rot = int(obj["rot"])
            changed.append(f"rotation {self.rot}")
        if obj.get("t") == "hello":
            w, h = obj.get("w", PANEL_W), obj.get("h", PANEL_H)
            if (w, h) != (PANEL_W, PANEL_H):
                self.error = f"device asked for {w}x{h}; this sender only makes {PANEL_W}x{PANEL_H}"
                self._wake()
            print(f"  hello: {json.dumps(obj)}")
        if changed:
            print("  device set: " + ", ".join(changed))

    async def _watchdog(self) -> None:
        while True:
            await asyncio.sleep(0.5)
            if self.error is not None:
                return
            now = time.perf_counter()
            if self.unacked:
                oldest = min(s.t_send for s in self.unacked.values())
                if now - oldest > ACK_TIMEOUT_S:
                    self.error = f"no acknowledgement for {ACK_TIMEOUT_S:.0f} s"
                    return
            if self.args.duration and now - self.t0 >= self.args.duration:
                self.error = "duration reached"
                return
            if self.args.max_frames and self.tot.produced >= self.args.max_frames \
                    and not self.unacked and self.waiting is None:
                self.error = "frame count reached"
                return

    async def _reporter(self) -> None:
        while True:
            await asyncio.sleep(self.args.report)
            w, self.win = self.win, Totals()
            rt = sorted(w.rtts)
            p95 = rt[min(len(rt) - 1, int(len(rt) * 0.95))] if rt else 0.0
            avg = sum(rt) / len(rt) if rt else 0.0
            kb = w.bytes_sent / w.sent / 1024 if w.sent else 0.0
            print(f"  t={time.perf_counter() - self.t0:7.1f}s made {w.produced / self.args.report:5.1f}/s"
                  f" sent {w.sent / self.args.report:5.1f}/s replaced {w.replaced}"
                  f" | {kb:5.1f} KB/frame {w.bytes_sent * 8 / self.args.report / 1e6:5.2f} Mbit/s"
                  f" | ack round trip avg {avg:5.1f} p95 {p95:5.1f} ms"
                  f" | unacked {len(self.unacked)} q{self.quality} {self.fps:g} fps"
                  + (f" | device dropped {w.dev_drop} errors {w.dev_err}" if w.dev_drop or w.dev_err else ""))
            if self.csv_file is not None:
                self.csv_file.flush()

    async def run(self) -> None:
        # Give the device a moment to say hello (rotation, quality, rate) before the first frame.
        try:
            first = await asyncio.wait_for(self.ws.recv(), timeout=self.args.hello_wait)
            if isinstance(first, str):
                try:
                    obj = json.loads(first)
                    if obj.get("t") == "hello":
                        self._apply(obj)
                except json.JSONDecodeError:
                    pass
        except asyncio.TimeoutError:
            print("  no hello from the device; using the command-line settings")
        if self.error is None:
            self.t0 = time.perf_counter()
            threading.Thread(target=self._producer, name="producer", daemon=True).start()
            tasks = [asyncio.create_task(c()) for c in
                     (self._sender, self._receiver, self._watchdog, self._reporter)]
            done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            self.stop.set()
            for t in pending:
                t.cancel()
            await asyncio.gather(*pending, return_exceptions=True)
            for t in done:
                exc = t.exception()
                if exc is not None and not isinstance(exc, ConnectionClosed):
                    self.error = self.error or f"{type(exc).__name__}: {exc}"
        self.stop.set()
        self._finish()
        try:
            await self.ws.close(1000, (self.error or "")[:100])
        except ConnectionClosed:
            pass

    def _finish(self) -> None:
        for s in self.unacked.values():
            self._row(s.frame, "unacked", s)
        if self.waiting is not None:
            self._row(self.waiting, "unsent")
        for f in (self.csv_file, self.stats_file):
            if f is not None:
                f.close()
        t = self.tot
        dur = max(time.perf_counter() - self.t0, 1e-6)
        rt = sorted(t.rtts)
        p95 = rt[min(len(rt) - 1, int(len(rt) * 0.95))] if rt else 0.0
        print(f"  session end ({self.error or 'device closed the connection'}): {dur:.1f} s,"
              f" produced {t.produced}, sent {t.sent}, acknowledged {t.acked},"
              f" replaced before sending {t.replaced}, device dropped {t.dev_drop},"
              f" device errors {t.dev_err}")
        print(f"  sent {t.sent / dur:.2f} fps, {t.bytes_sent / max(t.sent, 1) / 1024:.1f} KB/frame,"
              f" ack round trip avg {sum(rt) / len(rt) if rt else 0:.1f} ms p95 {p95:.1f} ms"
              f" max {rt[-1] if rt else 0:.1f} ms, most unacknowledged at once {t.max_unacked}"
              f" (limit {self.credit})")


# --------------------------------------------------------------------------- server


class Server:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.busy = False
        self.source = None
        self.sessions = 0
        self.log_dir: Path | None = None
        if args.log_dir:
            self.log_dir = Path(args.log_dir)
            self.log_dir.mkdir(parents=True, exist_ok=True)

    def _source(self):
        if self.source is None:
            if self.args.source == "pattern":
                self.source = PatternSource(self.args.pattern)
            else:
                self.source = FfmpegSource(self.args.source, self.args.fit, not self.args.no_overlay)
        return self.source

    def process_request(self, connection, request):
        if request.path.split("?")[0] != self.args.path:
            return connection.respond(http.HTTPStatus.NOT_FOUND, "not the live video path\n")
        if self.args.key and request.headers.get("X-Api-Key") != self.args.key:
            return connection.respond(http.HTTPStatus.UNAUTHORIZED, "bad X-Api-Key\n")
        if self.busy:  # one live session at a time (prior-art rule C12)
            return connection.respond(http.HTTPStatus.TOO_MANY_REQUESTS, "a session is already running\n")
        return None

    async def handler(self, ws) -> None:
        if self.busy:
            await ws.close(1013, "busy")
            return
        self.busy = True
        self.sessions += 1
        peer = ws.remote_address
        dev = ws.request.headers.get("X-Device-Id", "?")
        print(f"[{dt.datetime.now():%H:%M:%S}] session {self.sessions} from {peer[0]}:{peer[1]}"
              f" device {dev}")
        try:
            await Session(ws, self.args, self._source(), self.log_dir).run()
        except ConnectionClosed:
            pass
        finally:
            self.busy = False
            if self.args.once:
                self.done.set()

    async def main(self) -> None:
        self.done = asyncio.Event()
        async with serve(self.handler, self.args.host, self.args.port,
                         process_request=self.process_request,
                         compression=None,  # the device does not offer permessage-deflate
                         max_size=64 * 1024,  # device messages are small JSON
                         ping_interval=None,  # acknowledgements are the keepalive
                         max_queue=64):
            print(f"S4 sender: ws://{self.args.host}:{self.args.port}{self.args.path}")
            print(f"  source {self.args.source}"
                  + (f" ({self.args.pattern})" if self.args.source == "pattern" else "")
                  + f", quality {self.args.quality}, {self.args.fps:g} fps, rotation {self.args.rot},"
                  f" credit {self.args.credit}")
            for ip in local_addresses():
                print(f"  on the device console:  host {ip}:{self.args.port}")
            await self.done.wait()


def local_addresses() -> list[str]:
    import socket
    out: list[str] = []
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ip = info[4][0]
            if not ip.startswith("127.") and ip not in out:
                out.append(ip)
    except OSError:
        pass
    return out


# --------------------------------------------------------------------------- millisecond clock


def clock_window() -> None:
    """A window with the PC's wall-clock time in milliseconds, for the latency photo."""
    import tkinter as tk

    root = tk.Tk()
    root.title("S4 reference clock (same clock as the timestamp in the picture)")
    root.configure(bg="black")
    label = tk.Label(root, text="", font=("Consolas", 96, "bold"), fg="yellow", bg="black")
    label.pack(padx=30, pady=30)

    def tick() -> None:
        now = dt.datetime.now()
        label.config(text=now.strftime("%H:%M:%S.") + f"{now.microsecond // 1000:03d}")
        root.after(1, tick)

    tick()
    root.mainloop()


# --------------------------------------------------------------------------- entry


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("--host", default="0.0.0.0", help="address to listen on")
    p.add_argument("--port", type=int, default=8765)
    p.add_argument("--path", default=DEFAULT_PATH, help="WebSocket path")
    p.add_argument("--key", default="", help="require this X-Api-Key (empty: accept any)")
    p.add_argument("--source", default="pattern", help="'pattern' or a video file for ffmpeg")
    p.add_argument("--pattern", choices=("card", "flash", "sweep"), default="card")
    p.add_argument("--fit", choices=("contain", "cover"), default="contain",
                   help="how a video file is fitted into 1120x800")
    p.add_argument("--no-overlay", action="store_true",
                   help="video file: do not burn in the counter and timestamp")
    p.add_argument("--quality", type=int, default=60, choices=ALLOWED_Q)
    p.add_argument("--fps", type=float, default=15.0, help=f"{FPS_MIN}-{FPS_MAX}")
    p.add_argument("--rot", type=int, default=None, choices=(90, 270),
                   help="force the rotation (default: 90, or what the device's hello says)")
    p.add_argument("--credit", type=int, default=2,
                   help="send only while fewer than this many frames are unacknowledged")
    p.add_argument("--hello-wait", type=float, default=2.0, help="seconds to wait for the hello")
    p.add_argument("--log-dir", default=DEFAULT_LOG_DIR,
                   help="folder for the per-frame CSV and the device statistics ('' = none)")
    p.add_argument("--report", type=float, default=5.0, help="seconds between console summaries")
    p.add_argument("--duration", type=float, default=0.0, help="end each session after this many seconds")
    p.add_argument("--max-frames", type=int, default=0, help="end each session after this many frames")
    p.add_argument("--once", action="store_true", help="exit after the first session")
    p.add_argument("--clock", action="store_true", help="also open the millisecond clock window")
    p.add_argument("--clock-only", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("--dump-frame", metavar="FILE", help="write one frame as a .jpg and exit")
    p.add_argument("--verbose", action="store_true", help="print the device's statistics messages")
    a = p.parse_args(argv)
    if not FPS_MIN <= a.fps <= FPS_MAX:
        p.error(f"--fps must be {FPS_MIN}-{FPS_MAX}")
    if a.credit < 1:
        p.error("--credit must be at least 1")
    a.rot_forced = a.rot is not None
    if a.rot is None:
        a.rot = 90
    return a


def main() -> None:
    args = parse_args()
    if args.clock_only:
        clock_window()
        return
    if args.dump_frame:
        src = PatternSource(args.pattern) if args.source == "pattern" else \
            FfmpegSource(args.source, args.fit, not args.no_overlay)
        jpeg, q = encode(src.render(1, args.quality, args.fps), args.rot, args.quality)
        Path(args.dump_frame).write_bytes(jpeg)
        print(f"wrote {args.dump_frame}: {len(jpeg)} bytes, quality {q}, {PANEL_W}x{PANEL_H},"
              f" rotation {args.rot}")
        if isinstance(src, FfmpegSource):
            src.close()
        return
    clock = None
    if args.clock:
        try:
            clock = subprocess.Popen([sys.executable, os.path.abspath(__file__), "--clock-only"])
        except OSError as exc:
            print(f"could not start the clock window: {exc}")
    server = Server(args)
    try:
        asyncio.run(server.main())
    except KeyboardInterrupt:
        print("stopped")
    finally:
        if server.source is not None and isinstance(server.source, FfmpegSource):
            server.source.close()
        if clock is not None:
            clock.terminate()


if __name__ == "__main__":
    main()
