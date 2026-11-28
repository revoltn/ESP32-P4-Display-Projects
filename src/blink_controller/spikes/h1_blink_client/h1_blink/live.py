"""One supervised live view: open, record to a file, close cleanly (5.6).

This is a cut-down form of the state machine in the code study, section 3.3:
REQUEST -> CONNECT -> STREAMING -> TEARDOWN, with FAILED as the only other
exit. There is exactly one viewer (the file), so viewer fan-out, linger and
pre-emption do not appear. What is kept in full:

  - the caps and cooldowns are checked before Blink is asked for anything;
  - first video within 30 s, a 25 s stall limit, a 5 minute total cap;
  - the command is polled at the interval Blink gave;
  - teardown is always STOP frame, 0.3 s, close, mark the command done (B22);
  - nothing is ever retried. A failure ends the run and starts the cooldown.

The relay connection itself is made by the backend with its library's own code.
"""

from __future__ import annotations

import asyncio
import contextlib
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from . import rules
from .interface import BlinkAccess, LiveTicket, Relay, SpikeError
from .ledger import Ledger
from .model import Camera


@dataclass
class LiveResult:
    outcome: str = "not_started"
    failed: bool = True
    reason: str | None = None
    bytes: int = 0
    chunks: int = 0
    seconds_requested: int = 0
    t_ticket_s: float | None = None  # live-view request answered
    t_connected_s: float | None = None  # relay connected and authenticated
    t_first_byte_s: float | None = None  # first MPEG-TS bytes, from the request
    t_streaming_s: float | None = None  # first byte to last byte
    t_total_s: float | None = None
    transport: str | None = None
    token_mode: str = "real"
    token_in_reply: bool | None = None
    serial_matches_home: bool | None = None
    tls_verified: bool | None = None
    polls: int = 0
    poll_errors: int = 0
    ended_by_blink: bool = False
    stop_sent: bool = False
    command_done: str = "not attempted"
    relay_diagnostics: dict[str, Any] = field(default_factory=dict)
    ticket_fields: dict[str, Any] = field(default_factory=dict)
    file: str | None = None


# Non-secret parts of Blink's answer worth keeping for the report.
_TICKET_KEEP = (
    "polling_interval", "duration", "extended_duration", "continue_interval",
    "continue_warning", "type", "is_first_joiner", "is_multi_client_live_view_session",
    "join_available", "join_state", "new_command", "submit_logs",
    "_blinkpy_would_have_waited",
)


async def run_live(
    access: BlinkAccess,
    camera: Camera,
    *,
    seconds: int,
    out_file: Path,
    ledger: Ledger,
    token_mode: str = "real",
    clock=time.monotonic,
) -> LiveResult:
    """Open one live view and save it. Raises CapRefused before anything is sent
    when a cap applies; every later problem comes back inside the result."""
    if not 1 <= seconds <= rules.LIVE_MAX_SECONDS:
        raise SpikeError(f"--seconds must be between 1 and {rules.LIVE_MAX_SECONDS} (B24)")
    if token_mode not in ("real", "empty"):
        raise SpikeError("token mode must be 'real' or 'empty'")

    result = LiveResult(seconds_requested=seconds, token_mode=token_mode)
    ledger.begin_live(camera.key, camera.network_id, seconds)  # may raise CapRefused
    started = clock()
    hard_stop = started + rules.LIVE_MAX_SECONDS
    ticket: LiveTicket | None = None
    relay: Relay | None = None
    try:
        try:
            ticket = await access.live_start(camera, "liveview")
        except SpikeError as error:
            result.outcome, result.reason = "request_failed", str(error)
            return result
        result.t_ticket_s = clock() - started
        result.transport = ticket.scheme or "none"
        result.token_in_reply = bool(ticket.token)
        result.ticket_fields = {k: ticket.raw[k] for k in _TICKET_KEEP if k in ticket.raw}
        if ticket.serial_in_url and camera.serial:
            result.serial_matches_home = ticket.serial_in_url == camera.serial
        if ticket.scheme != "immis":
            result.outcome = "unsupported_transport"
            result.reason = f"Blink answered with transport '{result.transport}', not immis"
            return result
        if token_mode == "real" and not ticket.token:
            result.outcome = "no_token_in_reply"
            result.reason = "Blink's answer carried no live-view token; try --token empty"
            return result

        relay = access.open_relay(ticket, camera, token_mode)
        try:
            await asyncio.wait_for(relay.open(), timeout=20)
        except (SpikeError, OSError, asyncio.TimeoutError) as error:
            result.outcome = "relay_connect_failed"
            result.reason = (
                str(error) if isinstance(error, SpikeError) else type(error).__name__
            )
            return result
        result.t_connected_s = clock() - started
        result.tls_verified = relay.tls_verified

        await _record(access, relay, ticket, result, out_file, started, hard_stop, clock)
        return result
    except asyncio.CancelledError:
        # One Ctrl+C: end like any other session (teardown below) and keep the
        # result. Only a session that never delivered video counts as failed.
        # Not re-raised: the command line's only task is this run, and asyncio.run
        # still turns a second Ctrl+C into KeyboardInterrupt.
        result.outcome = "interrupted"
        result.reason = "stopped with Ctrl+C"
        result.failed = result.t_first_byte_s is None
        return result
    finally:
        # B22, in this order, whatever happened above (including Ctrl+C).
        if relay is not None:
            with contextlib.suppress(Exception):
                result.stop_sent = await relay.send_stop()
            await asyncio.sleep(rules.LIVE_STOP_WAIT_S)
            with contextlib.suppress(Exception):
                await relay.close()
            result.relay_diagnostics = dict(getattr(relay, "diagnostics", {}) or {})
            result.tls_verified = relay.tls_verified
        if ticket is not None and ticket.command_id is not None:
            try:
                await access.command_done(ticket.network_id, ticket.command_id)
                result.command_done = "ok"
            except SpikeError as error:
                result.command_done = f"failed: {error}"
            except Exception as error:  # never let teardown hide the real result
                result.command_done = f"failed: {type(error).__name__}"
        result.t_total_s = clock() - started
        hit_cap = clock() >= hard_stop
        ledger.end_live(camera.key, camera.network_id, failed=result.failed, hit_cap=hit_cap)


async def _record(
    access: BlinkAccess,
    relay: Relay,
    ticket: LiveTicket,
    result: LiveResult,
    out_file: Path,
    started: float,
    hard_stop: float,
    clock,
) -> None:
    ended = asyncio.Event()

    async def poll() -> None:
        if ticket.command_id is None:
            return
        interval = min(
            rules.LIVE_POLL_MAX_S, max(rules.LIVE_POLL_MIN_S, ticket.polling_interval_s)
        )
        while True:
            await asyncio.sleep(interval)
            try:
                status = await access.command_status(ticket.network_id, ticket.command_id)
            except Exception:
                result.poll_errors += 1
                continue
            result.polls += 1
            if status.ended:
                result.ended_by_blink = True
                ended.set()
                return

    poller = asyncio.create_task(poll())
    stream = relay.chunks().__aiter__()
    first_at: float | None = None
    last_at: float | None = None
    stop_at = hard_stop  # moved to "first byte + requested seconds" once bytes arrive
    out_file.parent.mkdir(parents=True, exist_ok=True)
    try:
        with out_file.open("wb") as sink:
            while True:
                now = clock()
                if first_at is None:
                    limit, waiting_for = rules.LIVE_FIRST_VIDEO_TIMEOUT_S, "first video"
                elif stop_at - now <= rules.LIVE_STALL_TIMEOUT_S:
                    limit, waiting_for = stop_at - now, "end of recording"
                else:
                    limit, waiting_for = rules.LIVE_STALL_TIMEOUT_S, "data"
                if limit <= 0:
                    result.outcome, result.failed = "completed", False
                    break

                next_chunk = asyncio.ensure_future(stream.__anext__())
                ended_wait = asyncio.ensure_future(ended.wait())
                try:
                    await asyncio.wait(
                        {next_chunk, ended_wait}, timeout=limit,
                        return_when=asyncio.FIRST_COMPLETED,
                    )
                finally:
                    ended_wait.cancel()
                    if not next_chunk.done():
                        next_chunk.cancel()
                        with contextlib.suppress(asyncio.CancelledError, Exception):
                            await next_chunk

                if next_chunk.done() and not next_chunk.cancelled():
                    try:
                        chunk = next_chunk.result()
                    except StopAsyncIteration:
                        if first_at is None:
                            result.outcome = "relay_closed_before_video"
                            result.reason = (
                                relay.error or "the relay closed without sending video"
                            )
                        else:
                            result.outcome, result.failed = "relay_closed_early", False
                            result.reason = relay.error
                        break
                    if first_at is None:
                        first_at = clock()
                        result.t_first_byte_s = first_at - started
                        stop_at = min(first_at + result.seconds_requested, hard_stop)
                    last_at = clock()
                    sink.write(chunk)
                    result.bytes += len(chunk)
                    result.chunks += 1
                    continue

                if ended.is_set():
                    if first_at is None:
                        result.outcome = "ended_by_blink_before_video"
                        result.reason = "Blink ended the command before any video arrived"
                    else:
                        result.outcome, result.failed = "ended_by_blink", False
                    break

                # Nothing arrived within `limit`.
                if waiting_for == "first video":
                    result.outcome = "no_video"
                    result.reason = (
                        f"no video within {rules.LIVE_FIRST_VIDEO_TIMEOUT_S:.0f} s (B20)"
                    )
                elif waiting_for == "end of recording":
                    result.outcome, result.failed = "completed", False
                else:
                    result.outcome = "stalled"
                    result.reason = f"no data for {rules.LIVE_STALL_TIMEOUT_S:.0f} s (B20)"
                break
    finally:
        poller.cancel()
        with contextlib.suppress(asyncio.CancelledError, Exception):
            await poller
        with contextlib.suppress(Exception):
            await stream.aclose()
        # In the finally block so that an interrupted session keeps its numbers.
        if first_at is not None and last_at is not None:
            result.t_streaming_s = last_at - first_at
        if result.bytes:
            result.file = out_file.name
        else:
            with contextlib.suppress(OSError):
                out_file.unlink()
