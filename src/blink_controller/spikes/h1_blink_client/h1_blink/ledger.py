"""Caps and cooldowns that have to survive between runs (5.4, 5.6, risk 11).

Every command-line run is a new process, so "40 opens per hour" or "120 s after
a failure" can only be honoured from a file. The file is shared by both
backends on purpose: the camera and the sync module do not care which library
woke them.

There is no switch to bypass a cap.
"""

from __future__ import annotations

import os
import time
from collections.abc import Callable
from pathlib import Path

from . import rules
from .interface import CapRefused
from .tokenstore import JsonFile


class Ledger:
    def __init__(self, path: Path, *, now: Callable[[], float] = time.time) -> None:
        self._file = JsonFile(path)
        self._now = now

    # ------------------------------------------------------------------ helpers
    def _load(self) -> dict:
        data = self._file.load()
        for section in ("opens", "blocked", "active", "snapshots"):
            if not isinstance(data.get(section), dict):
                data[section] = {}
        if not isinstance(data.get("logins"), list):
            data["logins"] = []
        return data

    def _prune(self, data: dict) -> None:
        now = self._now()
        data["opens"] = {
            key: [t for t in stamps if now - t < 3600]
            for key, stamps in data["opens"].items()
            if any(now - t < 3600 for t in stamps)
        }
        data["blocked"] = {k: v for k, v in data["blocked"].items() if v.get("until", 0) > now}
        data["active"] = {k: v for k, v in data["active"].items() if v.get("until", 0) > now}
        data["snapshots"] = {
            k: t for k, t in data["snapshots"].items()
            if now - t < rules.SNAPSHOT_MIN_INTERVAL_S
        }
        data["logins"] = [t for t in data["logins"] if now - t < 86400]

    # --------------------------------------------------------------- live view
    def check_live(self, camera_key: str, network_id: int) -> None:
        """Raise CapRefused when 5.6 forbids opening a live view right now."""
        data = self._load()
        self._prune(data)
        now = self._now()
        active = data["active"].get(str(network_id))
        if active:
            raise CapRefused(
                "another live view is open on this sync module (one at a time, B19); "
                f"it is released within {active['until'] - now:.0f} s at the latest",
                active["until"] - now,
            )
        blocked = data["blocked"].get(camera_key)
        if blocked:
            wait = blocked["until"] - now
            raise CapRefused(
                f"this camera is resting for another {wait:.0f} s ({blocked.get('why', 'cooldown')})",
                wait,
            )
        opens = data["opens"].get(camera_key, [])
        if len(opens) >= rules.LIVE_OPENS_PER_HOUR:
            wait = 3600 - (now - min(opens))
            raise CapRefused(
                f"{rules.LIVE_OPENS_PER_HOUR} live views were opened on this camera in the "
                f"last hour (B26); next one in {wait:.0f} s",
                wait,
            )

    def begin_live(self, camera_key: str, network_id: int, max_seconds: float) -> None:
        """Check, then count the open and claim the sync module. An open counts
        from the moment Blink is asked, whatever happens next."""
        self.check_live(camera_key, network_id)
        data = self._load()
        self._prune(data)
        now = self._now()
        data["opens"].setdefault(camera_key, []).append(now)
        data["active"][str(network_id)] = {
            "camera": camera_key,
            "pid": os.getpid(),
            # Start-up allowance plus teardown; a crashed run frees itself.
            "until": now + max_seconds + rules.LIVE_FIRST_VIDEO_TIMEOUT_S + 30,
        }
        self._file.save(data)

    def end_live(
        self, camera_key: str, network_id: int, *, failed: bool, hit_cap: bool
    ) -> None:
        data = self._load()
        self._prune(data)
        now = self._now()
        data["active"].pop(str(network_id), None)
        if failed:
            data["blocked"][camera_key] = {
                "until": now + rules.LIVE_FAIL_COOLDOWN_S,
                "why": "120 s cooldown after a failed live view, B25",
            }
        elif hit_cap:
            data["blocked"][camera_key] = {
                "until": now + rules.LIVE_REST_AFTER_CAP_S,
                "why": "60 s rest after the 5 minute cap, B24",
            }
        self._file.save(data)

    def live_active(self, network_id: int) -> bool:
        data = self._load()
        self._prune(data)
        return str(network_id) in data["active"]

    # --------------------------------------------------------------- snapshots
    def check_snapshot(self, camera_key: str, network_id: int) -> None:
        """Raise CapRefused when a snapshot may not be requested right now."""
        data = self._load()
        self._prune(data)
        now = self._now()
        if str(network_id) in data["active"]:
            raise CapRefused(
                "a live view is open on this sync module; nothing else is sent meanwhile (B11)"
            )
        last = data["snapshots"].get(camera_key)
        if last is not None:
            wait = rules.SNAPSHOT_MIN_INTERVAL_S - (now - last)
            raise CapRefused(
                f"one snapshot per camera per {rules.SNAPSHOT_MIN_INTERVAL_S:.0f} s (5.4); "
                f"wait {wait:.0f} s",
                wait,
            )

    def begin_snapshot(self, camera_key: str, network_id: int) -> None:
        """Check, then note the request. A request counts even if it then fails:
        the camera was woken either way."""
        self.check_snapshot(camera_key, network_id)
        data = self._load()
        self._prune(data)
        data["snapshots"][camera_key] = self._now()
        self._file.save(data)

    # ----------------------------------------------------------------- sign-in
    def begin_login(self) -> None:
        """Count one sign-in or PIN attempt; refuse when the local brake is reached."""
        data = self._load()
        self._prune(data)
        now = self._now()
        last_hour = [t for t in data["logins"] if now - t < 3600]
        if len(last_hour) >= rules.LOGIN_ATTEMPTS_PER_HOUR:
            wait = 3600 - (now - min(last_hour))
            raise CapRefused(
                f"{len(last_hour)} sign-in attempts in the last hour. Blink locks an account "
                f"for 24 h after too many codes; this tool stops here. Next attempt in "
                f"{wait / 60:.0f} min.",
                wait,
            )
        if len(data["logins"]) >= rules.LOGIN_ATTEMPTS_PER_DAY:
            wait = 86400 - (now - min(data["logins"]))
            raise CapRefused(
                f"{len(data['logins'])} sign-in attempts in the last 24 h; this tool stops "
                f"here. Next attempt in {wait / 3600:.1f} h.",
                wait,
            )
        data["logins"].append(now)
        self._file.save(data)

    # ------------------------------------------------------------------ report
    def describe(self, aliases: dict[str, str] | None = None) -> list[str]:
        aliases = aliases or {}
        data = self._load()
        self._prune(data)
        now = self._now()
        lines = [f"sign-in attempts in the last 24 h: {len(data['logins'])}"]
        for key, stamps in sorted(data["opens"].items()):
            lines.append(
                f"{aliases.get(key, 'camera')}: {len(stamps)} live view(s) opened in the last "
                f"hour (cap {rules.LIVE_OPENS_PER_HOUR})"
            )
        for key, entry in sorted(data["blocked"].items()):
            lines.append(
                f"{aliases.get(key, 'camera')}: resting {entry['until'] - now:.0f} s more "
                f"({entry.get('why', 'cooldown')})"
            )
        for entry in data["active"].values():
            lines.append(
                f"live view marked open on a sync module for up to "
                f"{entry['until'] - now:.0f} s more"
            )
        return lines
