"""Write out/H1_RESULTS.md from the result records in out/results/.

The shape follows the H1 row of the technical approach, section 7.2: per camera
type, is the live MPEG-TS playable, are the status fields present, and what are
the timings; for both candidate clients side by side. REPORT_TEMPLATE.md shows
the same shape empty.

Only result records are read. They hold aliases, product types, timings and
redacted request paths; no identifiers, serial numbers, tokens or addresses.
"""

from __future__ import annotations

import time
from collections import Counter
from pathlib import Path
from typing import Any

from . import backends, probe
from .workspace import TOOL_VERSION, Workspace, environment

REPORT_NAME = "H1_RESULTS.md"
DEVICE_KINDS = ("camera", "doorbell", "owl")


def _num(value: Any, digits: int = 1, unit: str = " s") -> str:
    return "-" if value is None else f"{value:.{digits}f}{unit}"


def _yes(value: Any) -> str:
    return {True: "yes", False: "NO", None: "-"}.get(value, str(value))


def _latest(records: list[dict]) -> tuple[dict[tuple, dict], Counter]:
    """Newest record per (backend, step, alias) and how often each was tried."""
    latest: dict[tuple, dict] = {}
    attempts: Counter = Counter()
    for record in records:
        alias = (record.get("camera") or record.get("sync_module") or {}).get("alias")
        key = (record.get("backend"), record.get("step"), alias)
        latest[key] = record
        attempts[key] += 1
    return latest, attempts


def _cameras(latest: dict[tuple, dict]) -> list[dict]:
    """Camera rows from the newest home read of any backend, by alias."""
    seen: dict[str, dict] = {}
    for backend in backends.BACKENDS:
        home = latest.get((backend, "home", None))
        for device in (home or {}).get("devices", []):
            if device.get("kind") in DEVICE_KINDS:
                seen.setdefault(device["alias"], device)
    order = {kind: index for index, kind in enumerate(DEVICE_KINDS)}
    return sorted(seen.values(), key=lambda d: (order.get(d["kind"], 9), d["alias"]))


def _streams(record: dict) -> str:
    checked = record.get("ffprobe") or {}
    parts = []
    for stream in checked.get("streams", []):
        if stream.get("type") == "video":
            parts.append(
                f"{stream.get('codec')} {stream.get('width')}x{stream.get('height')}"
                f" {stream.get('fps')} fps"
            )
        elif stream.get("type") == "audio":
            parts.append(
                f"{stream.get('codec')} {stream.get('sample_rate')} Hz {stream.get('channels')} ch"
            )
    return ", ".join(parts) or "-"


def _live_cell(record: dict | None) -> tuple[str, bool | None]:
    """Short text for one camera's newest live view, and whether it was playable."""
    if not record:
        return "not run", None
    detail = record.get("live") or {}
    if not detail.get("bytes"):
        return f"NO ({record.get('outcome')})", False
    playable = record.get("playable")
    if playable is None:
        return "bytes, not checked", None
    return ("yes" if playable else f"NO ({record.get('outcome')})"), bool(playable)


def _type_summary(cameras: list[dict], latest: dict[tuple, dict]) -> list[str]:
    """H1's own question: per camera type and client, a playable MPEG-TS and the
    status fields. A type passes for a client when any camera of it played."""
    lines: list[str] = []
    add = lines.append
    add("## 0. Summary per camera type (the H1 question)")
    add("")
    add("| Camera type | Cameras | Client | Live MPEG-TS playable | Time to first byte | "
        "Snapshot | Status fields missing |")
    add("|---|---|---|---|---|---|---|")
    groups: dict[tuple[str, str], list[dict]] = {}
    for camera in cameras:
        groups.setdefault((camera["kind"], camera.get("type") or "-"), []).append(camera)
    verdict: dict[str, list[bool | None]] = {backend: [] for backend in backends.BACKENDS}
    if not groups:
        add("| (no home-screen read yet) | | | | | | |")
    for (kind, kind_type), members in groups.items():
        aliases = ", ".join(c["alias"] for c in members)
        for backend in backends.BACKENDS:
            cells, played, firsts, snaps, missing = [], [], [], [], set()
            home = latest.get((backend, "home", None))
            for camera in members:
                alias = camera["alias"]
                text, ok = _live_cell(latest.get((backend, "live", alias)))
                cells.append(f"{alias} {text}" if len(members) > 1 else text)
                played.append(ok)
                live = latest.get((backend, "live", alias))
                first = ((live or {}).get("live") or {}).get("t_first_byte_s")
                if first is not None:
                    firsts.append(first)
                snap = latest.get((backend, "snapshot", alias))
                if snap:
                    total = (snap.get("timings") or {}).get("total_s")
                    snaps.append(f"{alias} {_num(total)}" if snap.get("ok")
                                 else f"{alias} NO ({snap.get('outcome')})")
                device = next((d for d in (home or {}).get("devices", [])
                               if d.get("alias") == alias), None)
                if device:
                    missing.update(device.get("missing", []))
            if any(ok is True for ok in played):
                verdict[backend].append(True)
            elif any(ok is False for ok in played):
                verdict[backend].append(False)
            else:
                verdict[backend].append(None)
            spread = (
                "-" if not firsts else _num(firsts[0]) if len(firsts) == 1
                else f"{min(firsts):.1f} to {max(firsts):.1f} s"
            )
            add(
                f"| {kind} / {kind_type} | {aliases} | {backend} | {'; '.join(cells)} | "
                f"{spread} | {'; '.join(snaps) or 'not run'} | "
                f"{(', '.join(sorted(missing)) or 'none') if home else 'home not read'} |"
            )
    add("")
    for backend in backends.BACKENDS:
        results = verdict[backend]
        if results and all(r is True for r in results):
            text = "yes, every camera type gave a playable live view"
        elif not results or any(r is None for r in results):
            text = "incomplete, not every camera type has a checked live view"
            if any(r is False for r in results):
                text += "; at least one type gave none that played"
        else:
            text = "NO, at least one camera type gave no playable live view"
        add(f"- **{backend}**: {text}.")
    add("")
    add("A camera type is the product code Blink reports (for example `catalina` is a battery "
        "outdoor camera and `lotus` the Video Doorbell); section 10 is where the models are named.")
    add("")
    return lines


def build_report(records: list[dict]) -> str:
    latest, attempts = _latest(records)
    cameras = _cameras(latest)
    env = environment()
    lines: list[str] = []
    add = lines.append

    add("# H1 result: Blink client spike")
    add("")
    add(
        f"Generated {time.strftime('%Y-%m-%d %H:%M UTC', time.gmtime())} by h1_blink "
        f"{TOOL_VERSION} from {len(records)} result record(s). Python {env['python']} on "
        f"{env['os']}; blinkpy {env['blinkpy']}; madmachinations client at ef2a7fd (vendored); "
        f"aiohttp {env['aiohttp']}; ffprobe {probe.tool_version('ffprobe') or 'not installed'}."
    )
    add("")
    add(
        "Cameras are named by alias. This file holds no account or device identifiers, "
        "serial numbers, tokens, addresses or camera names."
    )
    add("")
    lines.extend(_type_summary(cameras, latest))

    # ------------------------------------------------------------------ verdict
    add("## 1. H1 pass criteria, per camera and client")
    add("")
    add("| Camera | Kind / type | Client | Live MPEG-TS playable | Time to first byte | "
        "Bytes | Streams | Snapshot | Status fields missing in the home screen |")
    add("|---|---|---|---|---|---|---|---|---|")
    if not cameras:
        add("| (no home-screen read yet) | | | | | | | | |")
    for camera in cameras:
        for backend in backends.BACKENDS:
            alias = camera["alias"]
            live = latest.get((backend, "live", alias))
            snap = latest.get((backend, "snapshot", alias))
            home = latest.get((backend, "home", None))
            device = next(
                (d for d in (home or {}).get("devices", []) if d.get("alias") == alias), None
            )
            if live:
                detail = live.get("live", {})
                playable = _yes(live.get("playable")) if detail.get("bytes") else (
                    f"NO ({live.get('outcome')})"
                )
                first = _num(detail.get("t_first_byte_s"))
                size = f"{detail.get('bytes', 0):,}"
                streams = _streams(live)
            else:
                playable, first, size, streams = "not run", "-", "-", "-"
            if snap:
                timing = (snap.get("timings") or {}).get("total_s")
                snapshot = (
                    f"new picture in {_num(timing)}" if snap.get("ok")
                    else f"NO ({snap.get('outcome')})"
                )
            else:
                snapshot = "not run"
            missing = ", ".join(device["missing"]) if device else "home not read"
            add(
                f"| {alias} | {camera['kind']} / {camera.get('type') or '-'} | {backend} | "
                f"{playable} | {first} | {size} | {streams} | {snapshot} | {missing or 'none'} |"
            )
    add("")

    # ------------------------------------------------------------------ sign-in
    add("## 2. Sign-in")
    add("")
    add("| Client | Library | Result | Region host | Attempts | Note |")
    add("|---|---|---|---|---|---|")
    for backend in backends.BACKENDS:
        record = latest.get((backend, "login", None))
        if not record:
            add(f"| {backend} | | not run | | 0 | |")
            continue
        session = record.get("session") or {}
        add(
            f"| {backend} | {record.get('library')} | {record.get('outcome')} | "
            f"{session.get('region') or '-'} | {attempts[(backend, 'login', None)]} | "
            f"{record.get('error') or ''} |"
        )
        pin = latest.get((backend, "verify-pin", None))
        if pin:
            add(f"| {backend} | | PIN step: {pin.get('outcome')} | | "
                f"{attempts[(backend, 'verify-pin', None)]} | {pin.get('error') or ''} |")
    add("")

    # --------------------------------------------------------------------- home
    add("## 3. Status fields")
    add("")
    for backend in backends.BACKENDS:
        home = latest.get((backend, "home", None))
        if not home:
            add(f"**{backend}**: home screen not read.")
            add("")
            continue
        add(f"**{backend}**: `{home.get('endpoint')}`, {len(home.get('requests', []))} request(s).")
        add("")
        add("| Device | Kind / type | Present | Missing | The library's own model exposes |")
        add("|---|---|---|---|---|")
        for device in home.get("devices", []):
            add(
                f"| {device.get('alias')} | {device.get('kind')} / {device.get('type') or '-'} | "
                f"{', '.join(device.get('present', []))} | "
                f"{', '.join(device.get('missing', [])) or 'none'} | "
                f"{', '.join(device.get('library_model_attributes', [])) or '-'} |"
            )
        add("")
        configs = [
            record for (b, step, _), record in sorted(latest.items(), key=lambda i: str(i[0]))
            if b == backend and step == "camera-config"
        ]
        if configs:
            add("Per-camera status read (a second call, GET only):")
            add("")
            add("| Camera | Result | Adds over the home screen | Still missing |")
            add("|---|---|---|---|")
            for record in configs:
                add(
                    f"| {(record.get('camera') or {}).get('alias')} | {record.get('outcome')} | "
                    f"{', '.join(record.get('gained_over_home', [])) or '-'} | "
                    f"{', '.join(record.get('missing', [])) or '-'} |"
                )
            add("")

    # ---------------------------------------------------------------- snapshots
    add("## 4. Snapshots (rule B12)")
    add("")
    add("| Client | Camera | Outcome | Reference changed | Re-reads | Request | "
        "Command complete | Reference changed at | Total | Attempts |")
    add("|---|---|---|---|---|---|---|---|---|---|")
    rows = 0
    for backend in backends.BACKENDS:
        for camera in cameras:
            key = (backend, "snapshot", camera["alias"])
            record = latest.get(key)
            if not record:
                continue
            rows += 1
            timings = record.get("timings") or {}
            add(
                f"| {backend} | {camera['alias']} | {record.get('outcome')}"
                f"{': ' + record['error'] if record.get('error') else ''} | "
                f"{_yes(record.get('reference_changed'))} | {record.get('rereads', '-')} | "
                f"{_num(timings.get('request_s'))} | {_num(timings.get('command_complete_s'))} | "
                f"{_num(timings.get('reference_changed_s'))} | {_num(timings.get('total_s'))} | "
                f"{attempts[key]} |"
            )
    if not rows:
        add("| (none run) | | | | | | | | | |")
    add("")

    # --------------------------------------------------------------------- live
    add("## 5. Live views")
    add("")
    add("| Client | Camera | Outcome | Playable | First byte | Relay ready | Bytes | Streamed | "
        "Token | TLS verified | Serial in relay address = home screen | STOP sent | "
        "Command done | Attempts |")
    add("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    notes: list[str] = []
    rows = 0
    for backend in backends.BACKENDS:
        for camera in cameras:
            key = (backend, "live", camera["alias"])
            record = latest.get(key)
            if not record:
                continue
            rows += 1
            detail = record.get("live") or {}
            add(
                f"| {backend} | {camera['alias']} | {record.get('outcome')} | "
                f"{_yes(record.get('playable'))} | {_num(detail.get('t_first_byte_s'))} | "
                f"{_num(detail.get('t_connected_s'))} | {detail.get('bytes', 0):,} | "
                f"{_num(detail.get('t_streaming_s'))} | {detail.get('token_mode')} | "
                f"{_yes(detail.get('tls_verified'))} | {_yes(detail.get('serial_matches_home'))} | "
                f"{_yes(detail.get('stop_sent'))} | {detail.get('command_done')} | "
                f"{attempts[key]} |"
            )
            summary = (record.get("ffprobe") or {}).get("summary")
            pieces = [f"{backend} / {camera['alias']}:"]
            if record.get("error"):
                pieces.append(f"reason: {record['error']};")
            if summary:
                pieces.append(f"ffprobe: {summary};")
            if detail.get("relay_diagnostics"):
                pieces.append(f"relay: {detail['relay_diagnostics']};")
            if detail.get("ticket_fields"):
                pieces.append(f"Blink's answer: {detail['ticket_fields']};")
            pieces.append(
                f"command polls: {detail.get('polls', 0)} ok, {detail.get('poll_errors', 0)} failed."
            )
            notes.append(" ".join(pieces))
    if not rows:
        add("| (none run) | | | | | | | | | | | | | |")
    add("")
    for note in notes:
        add(f"- {note}")
    if notes:
        add("")

    # ------------------------------------------------------------------ storage
    add("## 6. Sync module storage status (first look for spike H3)")
    add("")
    for backend in backends.BACKENDS:
        found = [r for (b, step, _), r in latest.items() if b == backend and step == "storage-status"]
        if not found:
            add(f"**{backend}**: not run.")
            continue
        record = found[-1]
        fields = ", ".join(f"{k} = {v}" for k, v in (record.get("fields") or {}).items())
        add(f"**{backend}**: {fields or 'no known fields in the reply'}."
            + (f" Not in the reply: {', '.join(record['missing'])}." if record.get("missing") else ""))
    changes = [r for r in records if str(r.get("step", "")).startswith("storage-") and r["step"] != "storage-status"]
    for record in changes:
        add(f"- {record.get('backend')} {record['step']}: usb_state "
            f"{record.get('usb_state_before')} -> {record.get('usb_state_after')}")
    add("")

    # ----------------------------------------------------------------- requests
    add("## 7. Requests each client needed")
    add("")
    add("| Client | Step | Runs | Requests in the latest run | By status |")
    add("|---|---|---|---|---|")
    steps = ("login", "home", "camera-config", "snapshot", "live", "storage-status")
    for backend in backends.BACKENDS:
        for step in steps:
            found = [(k, r) for k, r in latest.items() if k[0] == backend and k[1] == step]
            if not found:
                continue
            runs = sum(attempts[k] for k, _ in found)
            requests = [len(r.get("requests", [])) for _, r in found]
            statuses: Counter = Counter()
            for _, record in found:
                statuses.update(str(q.get("status")) for q in record.get("requests", []))
            spread = (
                str(requests[0]) if len(set(requests)) == 1
                else f"{min(requests)} to {max(requests)}"
            )
            add(f"| {backend} | {step} | {runs} | {spread} | "
                f"{', '.join(f'{s} x{n}' for s, n in sorted(statuses.items()))} |")
    add("")

    # ----------------------------------------------------------------- failures
    add("## 8. Every failed step")
    add("")
    failed = [r for r in records if r.get("ok") is False and r.get("outcome") != "not_supported"]
    if not failed:
        add("None recorded.")
    for record in failed:
        alias = (record.get("camera") or {}).get("alias")
        add(f"- {record.get('when_utc')} {record.get('backend')} {record.get('step')}"
            f"{' ' + alias if alias else ''}: {record.get('outcome')}"
            f"{' - ' + record['error'] if record.get('error') else ''}")
    add("")

    # ------------------------------------------------------------------ not run
    add("## 9. Not run yet")
    add("")
    gaps = []
    for backend in backends.BACKENDS:
        for step in ("login", "home", "storage-status"):
            if not any(k[0] == backend and k[1] == step for k in latest):
                gaps.append(f"{backend} {step}")
        for camera in cameras:
            for step in ("snapshot", "live"):
                if (backend, step, camera["alias"]) not in latest:
                    gaps.append(f"{backend} {step} {camera['alias']}")
    add(", ".join(gaps) if gaps else "Nothing: every step ran for every camera and both clients.")
    add("")

    # ------------------------------------------------------------ by the owner
    add("## 10. Filled in by the owner")
    add("")
    add("`report` rewrites this file, so fill this part in last (or in a copy).")
    add("")
    add("| Alias | Kind / type code | Model (Outdoor 4, Outdoor 3rd gen, Video Doorbell, ...) |")
    add("|---|---|---|")
    for camera in cameras:
        add(f"| {camera['alias']} | {camera['kind']} / {camera.get('type') or '-'} | |")
    if not cameras:
        add("| | | |")
    add("")
    add("- Did the saved `.ts` files play in VLC or another player, with picture and sound? ")
    add("- Anything the Blink app showed meanwhile (new signed-in device, PIN e-mails, "
        "\"system busy\", a camera going offline): ")
    add("- Anything else that looked wrong: ")
    add("")
    return "\n".join(lines)


def write_report(workspace: Workspace) -> Path:
    path = workspace.out_dir / REPORT_NAME
    path.write_text(build_report(workspace.load_results()), encoding="utf-8")
    return path
