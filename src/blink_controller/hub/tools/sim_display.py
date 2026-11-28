#!/usr/bin/env python3
"""A stand-in for the display: scans a card-shaped folder and feeds a running hub.

    uv run python tools/sim_display.py --hub http://127.0.0.1:8780 --device-id display-1 \\
        --key <key> --card _card/volume

One pass does what the firmware does after boot:

    register -> config -> open the events channel (heartbeat) -> scan the card twice, `--settle`
    seconds apart -> ask the hub which ready clips it lacks -> upload them newest first, resuming
    after any interruption -> listen for the hub's events -> print a summary as JSON.

Faults, to exercise the hub and to show the firmware what must work:

    --cut-after BYTES   close the connection after BYTES body bytes of a clip's first PUT
    --cut-clips N       ... for the first N clips (default 1 when --cut-after is given)
    --corrupt N         send the first N clips damaged on their first attempt
    --corrupt-mode flip   bytes flipped in transit; the CRC is the true one  -> 422 crc_mismatch
                   torn   a torn read of the card: moov zeroed, CRC matches -> 422 not_playable

The protocol itself is in display_protocol.py and the readiness rules in card_scan.py; this file
is only the loop around them.
"""

from __future__ import annotations

import argparse
import json
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterator

from card_scan import Scanner
from display_protocol import (
    NET_ERRORS, ConnectionCut, HubLink, connect_events, crc32_bytes, read_from, read_hello, status_message, upload_clip,
)

FIRMWARE = "sim-0.1.0"
HARDWARE = "simulator"


@dataclass
class Faults:
    cut_after: int = 0
    cut_clips: int = 0
    corrupt: int = 0
    corrupt_mode: str = "flip"


@dataclass
class Summary:
    scanned: int = 0
    ready: int = 0
    not_ready: dict[str, str] = field(default_factory=dict)
    held_before: int = 0
    resumable: int = 0
    refused_by_hub: dict[str, str] = field(default_factory=dict)
    filed: int = 0
    held: int = 0
    requeued: int = 0
    failed: int = 0
    later: int = 0
    resumes: int = 0
    connections_cut: int = 0
    corrupt_sent: int = 0
    rejected_422: int = 0
    bytes_sent: int = 0
    seconds: float = 0.0
    events: dict[str, int] = field(default_factory=dict)
    tiles: int = 0
    config_etag: str = ""
    tz_posix: str = ""
    clips: list[dict[str, Any]] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return self.failed == 0 and self.later == 0


class EventsChannel(threading.Thread):
    """Keeps the events WebSocket open, sends the heartbeat, counts what the hub pushes."""

    def __init__(self, link: HubLink, heartbeat_s: float, log) -> None:
        super().__init__(daemon=True)
        self.link, self.heartbeat_s, self.log = link, heartbeat_s, log
        self.counts: dict[str, int] = {}
        self.messages: list[dict[str, Any]] = []
        self.hello: dict[str, Any] | None = None
        self.error: str | None = None
        self.figures = {"pending": 0, "uploaded": 0, "failed": 0, "usb_state": "host_idle"}
        self._ws = None
        self._halt = threading.Event()
        self._up = threading.Event()
        self._t0 = time.monotonic()

    def run(self) -> None:
        try:
            with connect_events(self.link) as ws:
                self.hello = read_hello(ws)
                self.counts["hello"] = 1
                self._ws = ws
                self._up.set()
                self._serve(ws)
        except Exception as exc:  # noqa: BLE001 - reported to the caller
            if not self._halt.is_set():
                self.error = f"{exc.__class__.__name__}: {exc}"
        finally:
            self._ws = None
            self._up.set()

    def _serve(self, ws) -> None:
        next_beat = 0.0
        while not self._halt.is_set():
            now = time.monotonic()
            if now >= next_beat:
                ws.send(self._status())
                next_beat = now + self.heartbeat_s
            try:
                text = ws.recv(timeout=0.25)
            except TimeoutError:
                continue
            try:
                msg = json.loads(text)
            except ValueError:
                continue
            self.messages.append(msg)
            self.counts[msg.get("t", "?")] = self.counts.get(msg.get("t", "?"), 0) + 1
            if msg.get("t") == "cmd":
                ws.send(json.dumps({"t": "cmd_result", "id": msg.get("id"), "ok": True, "detail": "simulated"}))

    def _status(self) -> str:
        f = self.figures
        return status_message(
            uptime=int(time.monotonic() - self._t0), usb_state=f["usb_state"], idle_s=412, free_mb=58000,
            pending=f["pending"], uploaded=f["uploaded"], failed=f["failed"],
        )

    def wait_ready(self, timeout: float = 15.0) -> bool:
        self._up.wait(timeout)
        return self.error is None and self.hello is not None

    def beat_now(self) -> None:
        if self._ws is not None and self.error is None:
            try:
                self._ws.send(self._status())
            except Exception:  # noqa: BLE001
                pass

    def stop(self) -> None:
        self._halt.set()
        self.join(timeout=5)


def damaged_body(file: Path, mode: str) -> tuple[bytes, str | None]:
    """A damaged copy of a clip and, for a torn read, the CRC the display would compute over it."""
    data = bytearray(file.read_bytes())
    if mode == "torn":
        at = data.rfind(b"moov")
        start = at - 4 if at >= 4 else len(data) // 2
        data[start:] = bytes(len(data) - start)  # the tail read back as zeros
        return bytes(data), crc32_bytes(bytes(data))
    for pos in range(len(data) // 3, len(data) // 3 + 64):
        data[pos] ^= 0xFF
    return bytes(data), None  # CRC stays the true file's: the damage happened after it was computed


def chunks_of(data: bytes, offset: int, size: int = 8192) -> Iterator[bytes]:
    for pos in range(offset, len(data), size):
        yield data[pos : pos + size]


def run_pass(link: HubLink, card: Path, volume: str, *, settle: float, faults: Faults, listen: float,
             heartbeat: float, limit: int | None, tiles_dir: Path | None, reset_reason: str, log) -> Summary:
    started = time.monotonic()
    summary = Summary()

    # 1. Register and fetch the configuration.
    answer = link.register(firmware=FIRMWARE, hardware=HARDWARE, capabilities={"live": False, "talk": False, "rot": 90}, reset_reason=reset_reason)
    if answer.status != 200:
        raise SystemExit(f"register failed: {answer.status} {answer.body}")
    summary.tz_posix = answer.body["tz_posix"]
    log(f"registered: hub {answer.body['hub_version']}, zone {answer.body['timezone']} ({summary.tz_posix}), config {answer.body['config_etag']}")
    config = link.get_config()
    if config.status == 200:
        summary.config_etag = config.body["etag"]
        again = link.get_config(summary.config_etag)
        log(f"config: version {config.body['version']}, {len(config.body['system']['cameras'])} camera(s); refetch with the ETag -> {again.status}")

    # 2. Events channel with the heartbeat.
    events = EventsChannel(link, heartbeat, log)
    events.start()
    if not events.wait_ready():
        log(f"events channel failed: {events.error}")

    # 3. Scan twice; a clip is ready when it did not change in between.
    scanner = Scanner(card, settle_s=settle)
    events.figures["usb_state"] = "scanning"
    result = scanner.scan()
    if settle > 0:
        log(f"first scan: {len(result.waiting) + len(result.ready)} candidate(s); waiting {settle:g} s for the second")
        time.sleep(settle)
        result = scanner.scan()
    summary.ready = len(result.ready)
    summary.not_ready = dict(result.waiting)
    summary.scanned = len(result.ready) + len(result.waiting)
    log(f"scan: {summary.ready} ready, {len(result.waiting)} not ready")
    for path, why in result.waiting.items():
        log(f"  not ready: {path} ({why})")

    # 4. Ask the hub what it lacks.
    ready = {c.path: c for c in result.ready}
    answer_q = link.query(volume, [(c.path, c.size) for c in result.ready])
    summary.refused_by_hub = dict(answer_q.rejected)
    todo = [p for p in ready if p in answer_q.missing or p in answer_q.partial]  # ready is newest first
    summary.resumable = len(answer_q.partial)
    summary.held_before = len(ready) - len(todo) - len(answer_q.rejected)
    log(f"hub: {len(answer_q.missing)} missing, {len(answer_q.partial)} partial, {summary.held_before} held, {len(answer_q.rejected)} refused")
    if limit is not None:
        todo = todo[:limit]

    # 5. Upload, newest first.
    events.figures.update(pending=len(todo), usb_state="uploading")
    events.beat_now()
    for index, path in enumerate(todo):
        cand = ready[path]
        cut_this = faults.cut_after > 0 and index < faults.cut_clips
        corrupt_this = index < faults.corrupt
        state = {"cut_done": False}

        def on_sent(attempt: int, total: int, _cut=cut_this, _state=state) -> None:
            if _cut and not _state["cut_done"] and total >= faults.cut_after:
                _state["cut_done"] = True
                raise ConnectionCut("simulated: connection cut mid-upload")

        log(f"  {path} ({cand.size} bytes){' [cut]' if cut_this else ''}{' [corrupt first]' if corrupt_this else ''}")
        entry: dict[str, Any] = {"path": path, "size": cand.size}
        start_offset = answer_q.partial.get(path, 0)
        if corrupt_this and start_offset == 0:
            data, torn_crc = damaged_body(cand.file, faults.corrupt_mode)
            summary.corrupt_sent += 1
            bad = upload_clip(link, volume, path, cand.file, body=lambda off, d=data: chunks_of(d, off), crc32=torn_crc, log=log)
            summary.bytes_sent += bad.bytes_sent
            entry["first_attempt"] = f"{bad.result} ({bad.detail})"
            log(f"    damaged copy -> {bad.answer.status if bad.answer else '?'} {bad.detail}; the clip goes back in the queue")
            if bad.result == "requeue":
                summary.rejected_422 += 1
                summary.requeued += 1
        outcome = upload_clip(link, volume, path, cand.file, start_offset=start_offset, on_sent=on_sent, log=log)
        summary.bytes_sent += outcome.bytes_sent
        summary.resumes += len(outcome.resumed_from)
        summary.connections_cut += 1 if state["cut_done"] else 0
        entry.update(result=outcome.result, attempts=outcome.attempts, resumed_from=outcome.resumed_from)
        if outcome.answer is not None and isinstance(outcome.answer.body, dict) and outcome.answer.body.get("path"):
            entry["filed_as"] = outcome.answer.body["path"]
        summary.clips.append(entry)
        if outcome.result == "filed":
            summary.filed += 1
            events.figures["uploaded"] += 1
        elif outcome.result == "held":
            summary.held += 1
        elif outcome.result == "requeue":
            summary.requeued += 1
            summary.rejected_422 += 1
        elif outcome.result == "later":
            summary.later += 1
        else:
            summary.failed += 1
            events.figures["failed"] += 1
        events.figures["pending"] = max(0, events.figures["pending"] - 1)
        log(f"    -> {outcome.result}{' as ' + entry['filed_as'] if 'filed_as' in entry else ''}"
            f"{' after resuming from ' + str(outcome.resumed_from) if outcome.resumed_from else ''}{' ' + outcome.detail if outcome.detail else ''}")

    # 6. Heartbeat with the final figures, then listen for what the hub pushes (stills arrive here).
    events.figures["usb_state"] = "host_idle"
    events.beat_now()
    deadline = time.monotonic() + listen
    while time.monotonic() < deadline:
        time.sleep(0.1)

    # 7. Tiles, as the summary screen fetches them.
    if tiles_dir is not None:
        tiles_dir.mkdir(parents=True, exist_ok=True)
        cams = link.cameras()
        for cam in (cams.body or {}).get("cameras", []) if cams.status == 200 else []:
            if not cam.get("still_etag"):
                continue
            tile = link.still(cam["id"], w=640, h=360, fit="cover")
            if tile.status == 200:
                (tiles_dir / f"{cam['id']}.jpg").write_bytes(tile.body)
                summary.tiles += 1
                again = link.still(cam["id"], w=640, h=360, fit="cover", etag=cam["still_etag"])
                log(f"  tile {cam['id']}: {len(tile.body)} bytes, etag {cam['still_etag']}; refetch with the ETag -> {again.status}")
            else:
                log(f"  tile {cam['id']}: hub answered {tile.status}")

    events.stop()
    summary.events = dict(events.counts)
    if events.error:
        log(f"events channel error: {events.error}")
    summary.seconds = round(time.monotonic() - started, 2)
    return summary


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--hub", default="http://127.0.0.1:8780", help="device listener of the hub")
    parser.add_argument("--device-id", default="display-1")
    parser.add_argument("--key", required=True, help="the display's key (X-Api-Key)")
    parser.add_argument("--card", type=Path, required=True, help="card root: the folder holding blink/")
    parser.add_argument("--volume", default=None, help="volume serial (default: from ../manifest.json, else FAKE-0001)")
    parser.add_argument("--settle", type=float, default=10.0, help="seconds between the two scans (default 10)")
    parser.add_argument("--listen", type=float, default=5.0, help="seconds to keep listening for events after the uploads")
    parser.add_argument("--heartbeat", type=float, default=30.0, help="seconds between status messages")
    parser.add_argument("--limit", type=int, default=None, help="upload at most this many clips")
    parser.add_argument("--cut-after", type=int, default=0, metavar="BYTES")
    parser.add_argument("--cut-clips", type=int, default=None, metavar="N")
    parser.add_argument("--corrupt", type=int, default=0, metavar="N")
    parser.add_argument("--corrupt-mode", choices=["flip", "torn"], default="flip")
    parser.add_argument("--tiles", type=Path, default=None, metavar="DIR", help="fetch each camera's 640x360 tile into DIR")
    parser.add_argument("--reset-reason", default="power_on")
    parser.add_argument("--loop", type=float, default=0, metavar="SECONDS", help="repeat the pass every SECONDS until interrupted")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args()

    volume = args.volume
    manifest = args.card.parent / "manifest.json"
    if volume is None and manifest.is_file():
        volume = json.loads(manifest.read_text(encoding="utf-8")).get("volume_serial")
    volume = volume or "FAKE-0001"

    def log(text: str) -> None:
        if not args.quiet:
            print(text, file=sys.stderr, flush=True)

    faults = Faults(
        cut_after=args.cut_after,
        cut_clips=args.cut_clips if args.cut_clips is not None else (1 if args.cut_after else 0),
        corrupt=args.corrupt, corrupt_mode=args.corrupt_mode,
    )
    link = HubLink(args.hub, args.device_id, args.key)
    ok = True
    try:
        while True:
            try:
                summary = run_pass(
                    link, args.card, volume, settle=args.settle, faults=faults, listen=args.listen,
                    heartbeat=args.heartbeat, limit=args.limit, tiles_dir=args.tiles, reset_reason=args.reset_reason, log=log,
                )
            except NET_ERRORS as exc:
                log(f"hub unreachable: {exc.__class__.__name__}: {exc}")
                ok = False
                if not args.loop:
                    break
            else:
                data = dict(summary.__dict__)
                data["ok"] = summary.ok
                print(json.dumps(data, indent=2))
                ok = summary.ok
                if not args.loop:
                    break
            time.sleep(args.loop)
    except KeyboardInterrupt:
        pass
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
