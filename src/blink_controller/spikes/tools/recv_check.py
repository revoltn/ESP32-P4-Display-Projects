#!/usr/bin/env python3
# /// script
# requires-python = ">=3.11"
# dependencies = [
#     "websockets>=13,<17",
#     "pillow>=10.1",
# ]
# ///
# SPDX-License-Identifier: MIT
"""Loopback check for send_mjpeg.py: a PC stand-in for the display.

Connects like the firmware does, then for every frame:

  * checks the 16-byte header ('B','J', version 1, flags 0, 800 x 1120, rising seq)
  * checks the JPEG by walking its markers: starts FFD8, ends FFD9, exactly one
    SOF0 (baseline sequential), 8-bit, 800 x 1120, three components sampled
    2x2 / 1x1 / 1x1 (4:2:0), Huffman tables present, no restart interval, no EXIF,
    no progressive or arithmetic markers, at most 256 KB
  * optionally decodes it with Pillow and looks at the four corner markers of the
    test card to prove the rotation direction (--decode, on by default)
  * waits --decode-ms (a stand-in for the hardware decoder), then acknowledges
  * checks from the receiving side that the sender never has more than two
    frames unacknowledged (the credit rule)

Exit code 0 when every check passed, 1 otherwise.

    uv run send_mjpeg.py --once --max-frames 200          # terminal 1
    uv run recv_check.py --frames 200                     # terminal 2
    uv run recv_check.py --frames 150 --decode-ms 90      # slow display: forces replacement
"""
from __future__ import annotations

import argparse
import asyncio
import io
import json
import struct
import sys
import time
from dataclasses import dataclass, field

from PIL import Image
from websockets.asyncio.client import connect
from websockets.exceptions import ConnectionClosed, InvalidHandshake, InvalidStatus, InvalidURI

HEADER = struct.Struct("<2sBBIIHH")
PANEL_W, PANEL_H = 800, 1120
JPEG_HARD_CAP = 256 * 1024
CREDIT = 2

SOF_NAMES = {0xC1: "extended sequential", 0xC2: "progressive", 0xC3: "lossless",
             0xC5: "differential sequential", 0xC6: "differential progressive",
             0xC7: "differential lossless", 0xC9: "arithmetic sequential",
             0xCA: "arithmetic progressive", 0xCB: "arithmetic lossless",
             0xCD: "arithmetic differential sequential", 0xCE: "arithmetic differential progressive",
             0xCF: "arithmetic differential lossless"}


def check_jpeg(data: bytes) -> list[str]:
    """Return the list of contract violations (empty = good)."""
    bad: list[str] = []
    if len(data) > JPEG_HARD_CAP:
        bad.append(f"{len(data)} bytes, above the 256 KB cap")
    if data[:2] != b"\xff\xd8":
        return bad + ["does not start with FFD8"]
    if data[-2:] != b"\xff\xd9":
        bad.append("does not end with FFD9")
    pos = 2
    sof0 = 0
    dht_classes: set[tuple[int, int]] = set()
    dqt = 0
    sos = 0
    while pos + 4 <= len(data):
        if data[pos] != 0xFF:
            bad.append(f"marker expected at offset {pos}")
            break
        m = data[pos + 1]
        if m == 0xFF:  # fill byte
            pos += 1
            continue
        seg = struct.unpack(">H", data[pos + 2:pos + 4])[0]
        body = data[pos + 4:pos + 2 + seg]
        if m == 0xC0:
            sof0 += 1
            prec, h, w, nf = struct.unpack(">BHHB", body[:6])
            if prec != 8:
                bad.append(f"sample precision {prec}, want 8")
            if (w, h) != (PANEL_W, PANEL_H):
                bad.append(f"picture is {w}x{h}, want {PANEL_W}x{PANEL_H}")
            if nf != 3:
                bad.append(f"{nf} components, want 3 (YCbCr)")
            else:
                samp = [body[6 + 3 * i + 1] for i in range(3)]
                if samp != [0x22, 0x11, 0x11]:
                    bad.append("sampling factors " + "/".join(f"{s >> 4}x{s & 15}" for s in samp)
                               + ", want 2x2/1x1/1x1 (4:2:0)")
        elif m in SOF_NAMES:
            bad.append(f"SOF marker FF{m:02X}: {SOF_NAMES[m]}, want baseline (FFC0)")
        elif m == 0xC4:
            i = 0
            while i < len(body):
                tc_th = body[i]
                dht_classes.add((tc_th >> 4, tc_th & 15))
                i += 17 + sum(body[i + 1:i + 17])
        elif m == 0xDB:
            dqt += 1
        elif m == 0xDD:
            ri = struct.unpack(">H", body[:2])[0]
            if ri:
                bad.append(f"restart interval {ri}, want none")
        elif m == 0xE1 and body[:4] == b"Exif":
            bad.append("EXIF segment present")
        elif m == 0xDA:
            sos += 1
            if body and body[0] != 3:
                bad.append(f"scan has {body[0]} components, want one interleaved scan of 3")
            break  # entropy-coded data follows
        pos += 2 + seg
    if sof0 != 1:
        bad.append(f"{sof0} SOF0 segments, want exactly 1")
    if sos != 1:
        bad.append("no SOS segment")
    if dqt == 0:
        bad.append("no quantisation tables")
    want = {(0, 0), (0, 1), (1, 0), (1, 1)}
    if not want <= dht_classes:
        bad.append(f"Huffman tables missing from the frame: have {sorted(dht_classes)}")
    # a second scan (progressive) or restart markers would show up in the entropy data
    scan = data[pos:]
    if any(scan.find(bytes((0xFF, 0xD0 + i))) != -1 for i in range(8)):
        bad.append("restart markers in the scan")
    if scan.count(b"\xff\xda") > 1:
        bad.append("more than one scan")
    return bad


def check_corners(data: bytes, rot: int) -> list[str]:
    """Decode, turn the picture back to landscape and look at the card's corner markers."""
    try:
        img = Image.open(io.BytesIO(data))
        img.load()
    except Exception as exc:  # noqa: BLE001
        return [f"Pillow cannot decode it: {exc}"]
    bad: list[str] = []
    if img.size != (PANEL_W, PANEL_H):
        bad.append(f"decoded size {img.size}")
    if img.mode not in ("RGB", "YCbCr"):
        bad.append(f"decoded mode {img.mode}")
    if getattr(img, "info", {}).get("progressive"):
        bad.append("Pillow reports a progressive file")
    back = Image.Transpose.ROTATE_270 if rot == 90 else Image.Transpose.ROTATE_90
    land = img.convert("RGB").transpose(back)
    expect = {"TL": ((20, 20), "red"), "TR": ((1100, 20), "green"),
              "BL": ((20, 780), "blue"), "BR": ((1100, 780), "yellow")}
    for name, (xy, colour) in expect.items():
        r, g, b = land.getpixel(xy)
        ok = {"red": r > 180 and g < 90 and b < 90,
              "green": g > 180 and r < 90 and b < 90,
              "blue": b > 180 and r < 90 and g < 90,
              "yellow": r > 180 and g > 180 and b < 90}[colour]
        if not ok:
            bad.append(f"corner {name}: expected {colour}, got rgb({r},{g},{b})")
    return bad


@dataclass
class Result:
    frames: int = 0
    bytes: int = 0
    bad_frames: int = 0
    problems: list[str] = field(default_factory=list)
    gaps: int = 0
    max_outstanding: int = 0
    intervals: list[float] = field(default_factory=list)
    sizes: list[int] = field(default_factory=list)
    switched: bool = False
    size_before: float = 0.0
    switch_index: int = 0

    def problem(self, text: str) -> None:
        if len(self.problems) < 20:
            self.problems.append(text)


async def run(args: argparse.Namespace) -> int:
    url = f"ws://{args.host}:{args.port}{args.path}"
    headers = {"X-Api-Key": args.key, "X-Device-Id": "recv-check"}
    res = Result()
    outstanding = 0  # frames received and not yet acknowledged, as the display would count them
    last_seq = 0
    last_t = 0.0
    queue: asyncio.Queue = asyncio.Queue()
    t_start = time.perf_counter()

    async with connect(url, additional_headers=headers, compression=None, max_size=2 * 1024 * 1024,
                       ping_interval=None) as ws:
        hello = {"t": "hello", "w": PANEL_W, "h": PANEL_H, "rot": args.rot, "fit": "contain"}
        if args.q:
            hello["q"] = args.q
        if args.fps:
            hello["fps"] = args.fps
        await ws.send(json.dumps(hello))

        async def decoder() -> None:
            """One frame at a time, like the display's video task."""
            nonlocal outstanding
            while True:
                seq, jpeg = await queue.get()
                t0 = time.perf_counter()
                problems = check_jpeg(jpeg)
                if args.decode and not problems and args.pattern_card:
                    problems += check_corners(jpeg, args.rot)
                if problems:
                    res.bad_frames += 1
                    for p in problems:
                        res.problem(f"frame {seq}: {p}")
                spent = (time.perf_counter() - t0) * 1000.0
                if args.decode_ms > spent:
                    await asyncio.sleep((args.decode_ms - spent) / 1000.0)
                outstanding -= 1
                await ws.send(json.dumps({"ack": seq, "dec_ms": round(max(spent, args.decode_ms))}))
                if args.switch_q and not res.switched and res.frames >= args.switch_after:
                    res.switched = True
                    res.size_before = sum(res.sizes) / max(len(res.sizes), 1)
                    res.switch_index = len(res.sizes)
                    await ws.send(json.dumps({"t": "set", "q": args.switch_q}))
                    print(f"  asked for quality {args.switch_q} after {res.frames} frames")

        dec_task = asyncio.create_task(decoder())
        try:
            async for msg in ws:
                now = time.perf_counter()
                if isinstance(msg, str):
                    print(f"  text from sender: {msg[:100]}")
                    continue
                if len(msg) < HEADER.size:
                    res.problem(f"message of {len(msg)} bytes is shorter than the header")
                    res.bad_frames += 1
                    continue
                magic, ver, flags, seq, pts, w, h = HEADER.unpack_from(msg)
                jpeg = msg[HEADER.size:]
                if magic != b"BJ":
                    res.problem(f"bad magic {magic!r}")
                if ver != 1:
                    res.problem(f"frame {seq}: version {ver}, want 1")
                if flags != 0:
                    res.problem(f"frame {seq}: flags {flags:#x}, want 0")
                if (w, h) != (PANEL_W, PANEL_H):
                    res.problem(f"frame {seq}: header says {w}x{h}")
                if seq <= last_seq:
                    res.problem(f"frame {seq} after {last_seq}: sequence did not rise")
                elif last_seq and seq != last_seq + 1:
                    res.gaps += seq - last_seq - 1
                last_seq = seq
                if last_t:
                    res.intervals.append((now - last_t) * 1000.0)
                last_t = now
                res.frames += 1
                res.bytes += len(jpeg)
                res.sizes.append(len(jpeg))
                outstanding += 1
                res.max_outstanding = max(res.max_outstanding, outstanding)
                if outstanding > CREDIT:
                    res.problem(f"frame {seq}: {outstanding} frames unacknowledged, credit rule broken")
                queue.put_nowait((seq, jpeg))
                if args.frames and res.frames >= args.frames:
                    break
            # let the decoder acknowledge what is queued, then leave
            while outstanding > 0 and not dec_task.done():
                await asyncio.sleep(0.01)
        except ConnectionClosed:
            pass
        finally:
            dec_task.cancel()

    dur = time.perf_counter() - t_start
    iv = sorted(res.intervals)
    p95 = iv[min(len(iv) - 1, int(len(iv) * 0.95))] if iv else 0.0
    sz = sorted(res.sizes)
    print(f"received {res.frames} frames in {dur:.1f} s ({res.frames / dur:.1f} fps),"
          f" {res.bytes / max(res.frames, 1) / 1024:.1f} KB/frame"
          f" (min {sz[0] / 1024 if sz else 0:.1f}, max {sz[-1] / 1024 if sz else 0:.1f}),"
          f" interval p95 {p95:.1f} ms")
    print(f"sequence gaps (frames the sender replaced): {res.gaps};"
          f" most frames unacknowledged at once: {res.max_outstanding} (limit {CREDIT})")
    if res.switched:
        tail = res.sizes[res.switch_index + 4:]  # skip the frames already in flight
        after = sum(tail) / max(len(tail), 1)
        print(f"quality switch: {res.size_before / 1024:.1f} KB/frame before,"
              f" {after / 1024:.1f} KB/frame after asking for {args.switch_q}")
        if tail and abs(after - res.size_before) < 0.02 * res.size_before:
            res.problem("frame size did not change after the quality request")
    if args.expect_gaps and res.gaps == 0:
        res.problem("expected the sender to replace frames (slow receiver), but saw no sequence gaps")
    if res.frames == 0:
        res.problem("no frames received")
    if res.problems:
        print(f"FAIL: {res.bad_frames} bad frames, {len(res.problems)} problems")
        for p in res.problems:
            print("  - " + p)
        return 1
    print("PASS: every header and every JPEG is as the contract says"
          + (", corner markers are where rotation " + str(args.rot) + " puts them"
             if args.decode and args.pattern_card else ""))
    return 0


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8765)
    p.add_argument("--path", default="/api/v1/live/s4/video")
    p.add_argument("--key", default="s4-spike")
    p.add_argument("--frames", type=int, default=100, help="stop after this many frames (0 = until closed)")
    p.add_argument("--decode-ms", type=float, default=12.0, help="pretend decode time per frame")
    p.add_argument("--rot", type=int, default=90, choices=(90, 270), help="rotation to ask for")
    p.add_argument("--q", type=int, default=0, help="quality to ask for in the hello (0 = sender's)")
    p.add_argument("--fps", type=float, default=0.0, help="rate to ask for in the hello (0 = sender's)")
    p.add_argument("--switch-q", type=int, default=0, help="ask for this quality part-way through")
    p.add_argument("--switch-after", type=int, default=50, help="frame count at which to switch")
    p.add_argument("--no-decode", dest="decode", action="store_false",
                   help="skip the Pillow decode and the corner check")
    p.add_argument("--not-card", dest="pattern_card", action="store_false",
                   help="the source is not the test card: skip the corner check")
    p.add_argument("--expect-gaps", action="store_true",
                   help="fail unless the sender replaced at least one frame")
    args = p.parse_args()
    try:
        sys.exit(asyncio.run(run(args)))
    except InvalidStatus as exc:
        print(f"FAIL: the sender refused the connection: HTTP {exc.response.status_code}")
        sys.exit(1)
    except (OSError, asyncio.TimeoutError, InvalidURI, InvalidHandshake) as exc:
        print(f"FAIL: cannot reach the sender: {exc}")
        sys.exit(1)


if __name__ == "__main__":
    main()
