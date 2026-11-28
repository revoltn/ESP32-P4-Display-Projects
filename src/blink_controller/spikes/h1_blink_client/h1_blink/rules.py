"""Numbers and small mechanisms that the design fixes for every Blink client.

Each constant names the rule it comes from: "5.x" is a section of
docs/technical_approach_v01.md, "Bnn" is a row of the catalogue in
docs/prior_art_code_study_v01.md section 3.2.
"""

from __future__ import annotations

import asyncio
import time
from collections.abc import AsyncIterator, Awaitable, Callable
from contextlib import asynccontextmanager

# --- commands (5.5) ---------------------------------------------------------
COMMAND_MIN_GAP_S = 0.3  # B7: commands serialised per account, at least 300 ms apart
COMMAND_POLL_STEP_S = 1.0  # B9: 1 s steps
COMMAND_POLL_CAP_S = 90.0  # B9: give up at 90 s

# --- snapshots (5.4, B12) ---------------------------------------------------
SNAPSHOT_REREADS = 6  # B12: up to 6 home-screen re-reads
SNAPSHOT_REREAD_GAP_S = 2.0  # B12: 2 s apart
SNAPSHOT_MIN_INTERVAL_S = 60.0  # 5.4: one request per camera per 60 s

# --- live sessions (5.6) ----------------------------------------------------
LIVE_MAX_SECONDS = 300  # B24: cap 5 minutes
LIVE_REST_AFTER_CAP_S = 60.0  # B24: then 60 s rest
LIVE_FAIL_COOLDOWN_S = 120.0  # B25: no automatic retry; 120 s cooldown after a failure
LIVE_OPENS_PER_HOUR = 40  # B26: opens per hour, per camera
LIVE_SESSIONS_PER_SYNC_MODULE = 1  # B19: one live view per sync module
LIVE_FIRST_VIDEO_TIMEOUT_S = 30.0  # B20: first video within 30 s, else failed
LIVE_STALL_TIMEOUT_S = 25.0  # B20: 25 s without data
LIVE_STOP_WAIT_S = 0.3  # B22: STOP frame, 0.3 s, close, mark the command done
LIVE_POLL_MIN_S = 1.0  # clamp for the polling interval Blink returns
LIVE_POLL_MAX_S = 15.0

# --- sign-in (B5, risk 11) --------------------------------------------------
# Not in the design: a local brake so that a confused afternoon cannot turn into
# the two-factor lockout described in research_findings 3.2. Every `login` or
# `verify-pin` that reaches the point of asking Blink for something counts.
LOGIN_ATTEMPTS_PER_HOUR = 4
LOGIN_ATTEMPTS_PER_DAY = 8

# IMMIS STOP frame: type 0x07, sequence 1, empty payload. Taken from
# ha-blink-plus (Apache-2.0, akramercury/ha-blink-plus at bd46ebc,
# custom_components/blink_plus/immis.py, STOP_PACKET).
IMMIS_STOP_FRAME = bytes([0x07]) + (1).to_bytes(4, "big") + (0).to_bytes(4, "big")

Clock = Callable[[], float]
Sleep = Callable[[float], Awaitable[None]]


class CommandGate:
    """B7: one command at a time per account, at least COMMAND_MIN_GAP_S apart."""

    def __init__(
        self,
        min_gap_s: float = COMMAND_MIN_GAP_S,
        *,
        clock: Clock = time.monotonic,
        sleep: Sleep = asyncio.sleep,
    ) -> None:
        self._min_gap_s = min_gap_s
        self._clock = clock
        self._sleep = sleep
        self._lock = asyncio.Lock()
        self._last_end: float | None = None
        self.commands = 0

    @asynccontextmanager
    async def slot(self) -> AsyncIterator[None]:
        async with self._lock:
            if self._last_end is not None:
                wait = self._min_gap_s - (self._clock() - self._last_end)
                if wait > 0:
                    await self._sleep(wait)
            self.commands += 1
            try:
                yield
            finally:
                self._last_end = self._clock()
