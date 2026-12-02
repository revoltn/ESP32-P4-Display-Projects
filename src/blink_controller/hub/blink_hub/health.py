"""The health watch (plan 5.2, FR-HEALTH-02 to -09): is the shield still working?

Each check is a pure function of a ``Snapshot`` (plain figures the hub already has) and its settings under
``system.health``, and returns a level and one plain sentence:

- ``ok``, ``warn`` (amber) or ``bad`` (red);
- ``unknown``: the hub cannot tell (no display reports its card's free space, Blink push is off, ...). It never
  alerts and never clears an announced problem;
- ``off``: the check is switched off in the configuration.

``HealthService`` builds the snapshot, runs the checks every minute (``EVERY_S``; the first run one minute after the
start, so a restart does not race the displays reconnecting) and remembers, per check, the last level it evaluated
and the last level it ANNOUNCED in the additive table ``health_state``. A change of the announced level among ok,
warn and bad is one health alert: a system event ``health_<check>``, an ``alerts`` row with rule ``health:<check>``
(so the normal targets, retries and delivery records apply), and a quiet ``health`` message to web pages and
displays. Back to ok is the "recovered" alert. Nothing repeats while a level stays; the table survives a restart, so
a restart does not alert again. Snooze ``all`` holds the alert back (stored with the reason ``snoozed``, nothing
sent); the level still counts as announced.

Also here, because the checks read them:

- ``push_marks(camera_id, ts, type)``: every motion push and press the hub accepted (push.py), kept 14 days, for the
  "no clips although movement was reported" check (the timeline may draw them later);
- the drive state from Blink's ``local_storage_usb_removed`` / ``..._inserted`` pushes, kept in ``meta``.

Nothing here may affect clip filing or alerts for camera events: every failure is caught and logged.
"""

from __future__ import annotations

import asyncio
import logging
import time
from dataclasses import dataclass, field
from typing import Any, Callable

from . import messages
from .config_models import HealthCfg
from .db import Database, dumps, loads

log = logging.getLogger(__name__)

EVERY_S = 60.0
FIRST_RUN_S = 60.0
MARKS_KEEP_DAYS = 14
MARK_SETTLE_S = 600.0  # a motion push younger than this may still be waiting for its clip
PRUNE_EVERY_S = 3600.0
DRIVE_META = "health_drive"
LEVELS = ("ok", "warn", "bad")
ORDER = {"ok": 0, "warn": 1, "bad": 2}

SCHEMA = """
-- Health watch (plan 5.2). Additive: the previous hub image ignores these tables.
CREATE TABLE IF NOT EXISTS health_state (
    check_id   TEXT PRIMARY KEY,
    level      TEXT NOT NULL,              -- ok | warn | bad | unknown | off, as last evaluated
    since      REAL NOT NULL,              -- when it entered that level
    text       TEXT NOT NULL DEFAULT '',
    alerted    TEXT NOT NULL DEFAULT 'ok', -- the last level announced: ok | warn | bad
    alerted_at REAL,
    updated_at REAL NOT NULL
);

-- Motion pushes and presses the hub accepted (push.py), 14 days.
CREATE TABLE IF NOT EXISTS push_marks (
    camera_id TEXT NOT NULL,
    ts        REAL NOT NULL,               -- when Blink stamped the push, UTC epoch
    type      TEXT NOT NULL                -- motion | press
);
CREATE INDEX IF NOT EXISTS push_marks_cam ON push_marks (camera_id, ts);
CREATE INDEX IF NOT EXISTS push_marks_ts ON push_marks (ts);
"""


def ensure_schema(db: Database) -> None:
    db.conn.executescript(SCHEMA)


def record_push_mark(db: Database, camera_id: str, ts: float, kind: str) -> None:
    """One accepted push. Never raises: a mark is worth less than the push it describes."""
    try:
        db.execute("INSERT INTO push_marks (camera_id, ts, type) VALUES (?, ?, ?)", (camera_id, float(ts), kind))
    except Exception:
        log.exception("health: could not store a push mark")


# ---- the snapshot ---------------------------------------------------------------------------------


@dataclass
class DisplaySnap:
    id: str
    name: str
    quiet_s: float | None  # seconds since the hub last heard from it; 0 = connected now; None = never heard from
    card_free_mb: float | None = None  # the display's own report (sd.free_mb); None = not reported
    drops_24h: int | None = None  # Wi-Fi drops in the last 24 h from its heartbeats; None = no figures


@dataclass
class Snapshot:
    now: float
    displays: list[DisplaySnap] = field(default_factory=list)
    drive_state: str | None = None  # removed | inserted | None (never reported)
    drive_at: float | None = None
    drive_source: str | None = None  # push | display
    motion: dict[str, int] = field(default_factory=dict)  # camera id -> motion pushes in the no-clips window
    clips: dict[str, int] = field(default_factory=dict)  # camera id -> clips filed in the window
    camera_names: dict[str, str] = field(default_factory=dict)
    push_on: bool = False
    push_state: str = "off"
    push_detail: str = ""
    push_since: float | None = None
    blink_state: str = "not_configured"
    blink_since: float | None = None
    batteries: dict[str, str | None] | None = None  # camera id -> ok | low | None; None = no status read yet
    share_total: int | None = None
    share_free: int | None = None
    detector_on: bool = True
    detector_state: str = "idle"
    detector_reason: str | None = None


@dataclass
class Result:
    level: str  # ok | warn | bad | unknown | off
    text: str


def minutes(seconds: float) -> str:
    """"3 min", "1 h 20 min", "2 days" for a sentence."""
    m = int(max(0.0, seconds) // 60)
    if m < 60:
        return f"{m} min"
    h, m = divmod(m, 60)
    if h < 48:
        return f"{h} h {m} min" if m else f"{h} h"
    return f"{h // 24} days"


def _names(items: list[str]) -> str:
    return items[0] if len(items) == 1 else ", ".join(items[:-1]) + " and " + items[-1]


# ---- the checks (pure) ----------------------------------------------------------------------------


def check_display_offline(s: Snapshot, c: HealthCfg) -> Result:
    if not s.displays:
        return Result("unknown", "No display is registered with this hub.")
    limit = c.display_offline.minutes * 60
    heard = [d for d in s.displays if d.quiet_s is not None]
    if not heard:
        return Result("unknown", "No display has connected to the hub yet.")
    gone = sorted((d for d in heard if d.quiet_s >= limit), key=lambda d: -d.quiet_s)  # type: ignore[operator]
    if gone:
        first = gone[0]
        more = f" ({len(gone) - 1} more)" if len(gone) > 1 else ""
        return Result("bad", f"Display {first.name} has not been in touch for {minutes(first.quiet_s or 0)}{more}.")
    late = [d for d in heard if (d.quiet_s or 0) > 0]
    if late:
        d = max(late, key=lambda x: x.quiet_s or 0)
        return Result("ok", f"Display {d.name} was last in touch {minutes(d.quiet_s or 0)} ago (a problem after {c.display_offline.minutes} min).")
    return Result("ok", "Every display is connected." if len(heard) > 1 else f"Display {heard[0].name} is connected.")


def check_drive_removed(s: Snapshot, c: HealthCfg) -> Result:
    if s.drive_state == "removed":
        when = f" {minutes(s.now - s.drive_at)} ago" if s.drive_at else ""
        return Result("bad", f"Blink reported the Sync Module's USB drive removed{when}: clips are not being saved to it.")
    if s.drive_state == "inserted":
        how = "a display saw the Sync Module write to it" if s.drive_source == "display" else "Blink reported it inserted"
        return Result("ok", f"The Sync Module has its drive ({how}).")
    return Result("ok", "Blink has not reported the drive removed.")


def check_no_clips(s: Snapshot, c: HealthCfg) -> Result:
    hours = c.no_clips.hours
    if not s.push_on and not s.motion:
        return Result("unknown", "Needs Blink push (switched off) to compare movement with the clips filed.")
    missing = sorted(cam for cam, n in s.motion.items() if n >= c.no_clips.min_motion and s.clips.get(cam, 0) == 0)
    if missing:
        cam = missing[0]
        name = s.camera_names.get(cam, cam)
        more = f" ({_names([s.camera_names.get(m, m) for m in missing[1:]])} too)" if len(missing) > 1 else ""
        return Result("warn", f"No clip from {name} in {hours} h although Blink reported movement {s.motion[cam]} times{more}.")
    moved = sum(s.motion.values())
    if not moved:
        return Result("ok", f"No movement was reported in the last {hours} h.")
    return Result("ok", f"Clips arrived for the movement Blink reported in the last {hours} h.")


def check_blink_signin(s: Snapshot, c: HealthCfg) -> Result:
    if s.blink_state == "not_configured":
        return Result("unknown", "Blink is not set up on this hub.")
    if s.blink_state == "ok":
        return Result("ok", "The hub is signed in to Blink.")
    gone = s.now - (s.blink_since if s.blink_since is not None else s.now)
    what = "Blink needs a new sign-in (System page)" if s.blink_state == "needs_login" else "Blink cannot be reached"
    if gone >= c.blink_signin.minutes * 60:
        return Result("bad", f"{what}, for {minutes(gone)}: no snapshots, live view or camera status.")
    return Result("ok", f"{what} for {minutes(gone)}; a problem after {c.blink_signin.minutes} min.")


def check_push(s: Snapshot, c: HealthCfg) -> Result:
    if not s.push_on:
        return Result("unknown", "Blink push is switched off, so presses and movement arrive only with the clips.")
    if s.push_state == "connected":
        return Result("ok", "Blink push is connected.")
    gone = s.now - (s.push_since if s.push_since is not None else s.now)
    detail = f" ({s.push_detail})" if s.push_detail else ""
    if gone >= c.push.minutes * 60:
        return Result("warn", f"Blink push has not been connected for {minutes(gone)}{detail}: doorbell presses arrive late.")
    return Result("ok", f"Blink push is {s.push_state}{detail}; a problem after {c.push.minutes} min.")


def check_battery(s: Snapshot, c: HealthCfg) -> Result:
    if not s.batteries:
        return Result("unknown", "No camera status from Blink yet.")
    low = sorted(s.camera_names.get(cam, cam) for cam, b in s.batteries.items() if b == "low")
    if low:
        return Result("warn", f"Battery low: {_names(low)}.")
    return Result("ok", "No camera reports a low battery.")


def check_share_space(s: Snapshot, c: HealthCfg) -> Result:
    if not s.share_total or s.share_free is None:
        return Result("unknown", "The share's free space cannot be read.")
    pct = 100.0 * s.share_free / s.share_total
    text = f"{pct:.0f} % free on the share ({s.share_free / 1024**3:.1f} GB of {s.share_total / 1024**3:.0f} GB)"
    if pct < c.share_space.min_free_pct:
        return Result("warn", f"Only {text}.")
    return Result("ok", f"{text[0].upper()}{text[1:]}.")


def check_card_space(s: Snapshot, c: HealthCfg) -> Result:
    known = [d for d in s.displays if d.card_free_mb is not None]
    if not known:
        return Result("unknown", "No display reports its card's free space yet (the firmware does not measure it), so this is not checked.")
    limit_mb = c.card_space.min_free_gb * 1024
    low = sorted((d for d in known if (d.card_free_mb or 0) < limit_mb), key=lambda d: d.card_free_mb or 0)
    if low:
        d = low[0]
        return Result("warn", f"The card in display {d.name} has {(d.card_free_mb or 0) / 1024:.1f} GB free.")
    least = min(known, key=lambda d: d.card_free_mb or 0)
    return Result("ok", f"The card in display {least.name} has {(least.card_free_mb or 0) / 1024:.1f} GB free.")


_DETECTOR_TEXT = {
    "no_model": "The object detector's model file is missing: clips are not labelled and rules that need a label do not fire.",
    "bad_model": "The object detector's model file is damaged: clips are not labelled and rules that need a label do not fire.",
    "no_opencv": "OpenCV is missing on the hub: clips are not labelled and rules that need a label do not fire.",
}


def check_detector(s: Snapshot, c: HealthCfg) -> Result:
    if not s.detector_on:
        return Result("unknown", "Object detection is switched off in the configuration.")
    if s.detector_state == "unavailable":
        return Result("warn", _DETECTOR_TEXT.get(s.detector_reason or "", f"The object detector cannot run ({s.detector_reason or 'unknown reason'})."))
    return Result("ok", "The object detector is ready.")


def check_wifi(s: Snapshot, c: HealthCfg) -> Result:
    known = [d for d in s.displays if d.drops_24h is not None]
    if not known:
        return Result("unknown", "No Wi-Fi figures from a display in the last 24 h.")
    worst = max(known, key=lambda d: d.drops_24h or 0)
    n = worst.drops_24h or 0
    if n > c.wifi.max_drops:
        return Result("warn", f"Display {worst.name} lost Wi-Fi {n} times in the last 24 h.")
    return Result("ok", f"Display {worst.name}: {n} Wi-Fi {'drop' if n == 1 else 'drops'} in the last 24 h.")


@dataclass(frozen=True)
class Check:
    id: str
    title: str
    run: Callable[[Snapshot, HealthCfg], Result]


CHECKS: tuple[Check, ...] = (
    Check("display_offline", "Display offline", check_display_offline),
    Check("drive_removed", "Drive removed", check_drive_removed),
    Check("no_clips", "No clips", check_no_clips),
    Check("blink_signin", "Blink sign-in", check_blink_signin),
    Check("push", "Blink push", check_push),
    Check("battery", "Camera batteries", check_battery),
    Check("share_space", "Share space", check_share_space),
    Check("card_space", "Card space", check_card_space),
    Check("detector", "Object detector", check_detector),
    Check("wifi", "Display Wi-Fi", check_wifi),
)
TITLES = {c.id: c.title for c in CHECKS}


def run_checks(s: Snapshot, cfg: HealthCfg) -> dict[str, Result]:
    """Every check, in order. A check switched off is ``off``; one that raises is ``unknown``."""
    out: dict[str, Result] = {}
    for check in CHECKS:
        if not getattr(cfg, check.id).on:
            out[check.id] = Result("off", "Switched off in the configuration.")
            continue
        try:
            out[check.id] = check.run(s, cfg)
        except Exception as exc:  # a bug in one check must not hide the others
            log.exception("health: check %s failed", check.id)
            out[check.id] = Result("unknown", f"The check failed ({type(exc).__name__}).")
    return out


def overall(levels: list[str]) -> str:
    """The worst of ok, warn and bad; unknown and off do not count."""
    worst = "ok"
    for level in levels:
        if level in ORDER and ORDER[level] > ORDER[worst]:
            worst = level
    return worst


def decide(alerted: str, level: str) -> bool:
    """Does a newly evaluated ``level`` make an alert, given the level last ``alerted``? Pure."""
    if level not in LEVELS:
        return False  # unknown and off neither alert nor clear
    return level != alerted


def alert_title(check_id: str, level: str) -> str:
    title = TITLES.get(check_id, check_id)
    return f"Health: {title} - recovered" if level == "ok" else f"Health: {title}"


# ---- the service ----------------------------------------------------------------------------------


class HealthService:
    def __init__(self, hub: Any) -> None:
        self.hub = hub
        self.db: Database = hub.db
        self.every_s = EVERY_S
        self.first_run_s = FIRST_RUN_S
        self._wake = asyncio.Event()
        self._blink_seen: tuple[str, float] | None = None
        self._pruned_at = 0.0
        self.last_run: float | None = None
        self.announced = 0

    def cfg(self) -> HealthCfg:
        return self.hub.config.doc.system.health

    def poke(self) -> None:
        """Something changed that should be looked at now (the drive was removed)."""
        self._wake.set()

    # ---- the drive (Blink's local storage pushes) ---------------------------------------------------

    def drive(self) -> dict[str, Any]:
        return loads(self.db.get_meta(DRIVE_META), {}) or {}

    def drive_changed(self, state: str, at: float, source: str = "push") -> None:
        """``removed`` or ``inserted``, stamped ``at``. An older report than the one kept is ignored."""
        if state not in ("removed", "inserted"):
            return
        current = self.drive()
        if current.get("at") is not None and float(current["at"]) > at:
            return
        self.db.set_meta(DRIVE_META, dumps({"state": state, "at": at, "source": source}))
        log.info("health: the drive is %s (%s)", state, source)
        self.poke()

    # ---- the snapshot (reads only) -----------------------------------------------------------------

    def snapshot(self, now: float | None = None) -> Snapshot:
        hub = self.hub
        now = time.time() if now is None else now
        doc = hub.config.doc
        cfg = doc.system.health
        s = Snapshot(now=now)
        s.camera_names = {c.id: c.name for c in doc.system.cameras}

        # Displays: contact, card space, Wi-Fi drops.
        for d in hub.devices.list():
            quiet: float | None
            if d["connected"] or (d["online"] and d["last_seen_ts"] is None):
                quiet = 0.0
            elif d["last_seen_ts"] is None:
                quiet = None
            else:
                quiet = 0.0 if d["online"] else max(0.0, now - float(d["last_seen_ts"]))
            sd = ((d.get("status") or {}).get("sd") or {})
            free = sd.get("free_mb")
            drops = None
            if cfg.wifi.on:
                try:
                    drops = self._drops_24h(d["id"], now)
                except Exception:
                    log.exception("health: Wi-Fi figures for %s", d["id"])
            s.displays.append(DisplaySnap(
                id=d["id"], name=d["name"], quiet_s=quiet,
                card_free_mb=float(free) if isinstance(free, (int, float)) and not isinstance(free, bool) else None,
                drops_24h=drops,
            ))

        # The drive: Blink's pushes, or a display that saw the Sync Module write after a removal.
        drive = self.drive()
        if drive.get("state") == "removed":
            back = self._display_saw_writes_after(float(drive.get("at") or 0))
            if back is not None:
                self.drive_changed("inserted", back, source="display")
                drive = self.drive()
        s.drive_state, s.drive_at, s.drive_source = drive.get("state"), drive.get("at"), drive.get("source")

        # Movement pushes against clips filed.
        since = now - cfg.no_clips.hours * 3600
        s.motion = {r["camera_id"]: int(r["n"]) for r in self.db.all(
            "SELECT camera_id, COUNT(*) AS n FROM push_marks WHERE type='motion' AND ts >= ? AND ts <= ? GROUP BY camera_id",
            (since, now - MARK_SETTLE_S),
        )}
        s.clips = {r["camera_id"]: int(r["n"]) for r in self.db.all(
            # Clips from the card only: a live view the hub saved itself (volume 'live') says nothing about the drive.
            "SELECT camera_id, COUNT(*) AS n FROM clips WHERE state='complete' AND camera_id IS NOT NULL AND volume <> 'live' "
            "AND (start_utc >= ? OR completed_at >= ?) GROUP BY camera_id",
            (since - MARK_SETTLE_S, since),
        )}

        # Blink and push.
        push = hub.push
        s.push_on = push.enabled()
        s.push_state, s.push_detail = push.state, push.detail
        s.push_since = push.since if push.since is not None else hub.started_at
        state = hub.blink.state
        if self._blink_seen is None or self._blink_seen[0] != state:
            self._blink_seen = (state, now if self._blink_seen is not None else (hub.started_at or now))
        s.blink_state, s.blink_since = state, self._blink_seen[1]
        s.batteries = {cam: st.get("battery") for cam, st in hub.camera_status.items()} or None

        # The share.
        try:
            import shutil

            usage = shutil.disk_usage(hub.settings.share_dir)
            s.share_total, s.share_free = usage.total, usage.free
        except OSError:
            pass

        # The detector.
        s.detector_on = doc.system.detection.objects.enabled
        det = hub.detection.describe()
        s.detector_state, s.detector_reason = str(det.get("state") or ""), det.get("reason")
        return s

    def _drops_24h(self, device_id: str, now: float) -> int | None:
        rows = self.db.all(
            "SELECT drops FROM device_metrics WHERE device_id=? AND ts >= ? AND drops IS NOT NULL ORDER BY ts", (device_id, now - 86400),
        )
        if not rows:
            return None
        total, prev = 0, None
        for r in rows:  # the counter restarts with the display (devices.metrics does the same)
            n = int(r["drops"])
            if prev is not None:
                total += n - prev if n >= prev else n
            prev = n
        return total

    def _display_saw_writes_after(self, at: float) -> float | None:
        for row in self.db.all("SELECT status, status_at FROM devices WHERE status_at IS NOT NULL AND status_at > ?", (at,)):
            usb = (loads(row["status"], {}) or {}).get("usb") or {}
            if usb.get("state") == "host_writing":
                return float(row["status_at"])
        return None

    # ---- evaluating ---------------------------------------------------------------------------------

    def _stored(self) -> dict[str, Any]:
        return {r["check_id"]: r for r in self.db.all("SELECT * FROM health_state")}

    def report(self, now: float | None = None) -> dict[str, Any]:
        """For GET /health: every check as it is now, with since-when. Evaluates, never alerts."""
        now = time.time() if now is None else now
        cfg = self.cfg()
        results = run_checks(self.snapshot(now), cfg)
        stored = self._stored()
        checks = []
        for check in CHECKS:
            r = results[check.id]
            row = stored.get(check.id)
            since = float(row["since"]) if row is not None and row["level"] == r.level else None
            checks.append({"id": check.id, "title": check.title, "level": r.level, "text": r.text, "since": since})
        return {
            "level": overall([c["level"] for c in checks]),
            "alerts": cfg.enabled,
            "checked_at": self.last_run,
            "now": now,
            "checks": checks,
        }

    def evaluate(self, now: float | None = None) -> list[tuple[str, str, str]]:
        """One round: store every level, announce each change. Returns the (check, level, was) announced."""
        now = time.time() if now is None else now
        cfg = self.cfg()
        results = run_checks(self.snapshot(now), cfg)
        stored = self._stored()
        announced: list[tuple[str, str, str]] = []
        for check in CHECKS:
            r = results[check.id]
            row = stored.get(check.id)
            if row is None:
                self.db.execute(
                    "INSERT INTO health_state (check_id, level, since, text, alerted, alerted_at, updated_at) VALUES (?, ?, ?, ?, 'ok', NULL, ?)",
                    (check.id, r.level, now, r.text, now),
                )
                alerted = "ok"
            else:
                since = float(row["since"]) if row["level"] == r.level else now
                self.db.execute(
                    "UPDATE health_state SET level=?, since=?, text=?, updated_at=? WHERE check_id=?",
                    (r.level, since, r.text, now, check.id),
                )
                alerted = row["alerted"] if row["alerted"] in LEVELS else "ok"
            if cfg.enabled and decide(alerted, r.level):
                try:
                    self._announce(check, r, alerted, now)
                except Exception:
                    log.exception("health: announcing %s failed", check.id)
                    continue
                self.db.execute("UPDATE health_state SET alerted=?, alerted_at=? WHERE check_id=?", (r.level, now, check.id))
                announced.append((check.id, r.level, alerted))
        self.last_run = now
        self._prune(now)
        return announced

    def _announce(self, check: Check, r: Result, was: str, now: float) -> None:
        hub = self.hub
        doc = hub.config.doc
        cfg = doc.system.health
        title = alert_title(check.id, r.level)
        text = f"Recovered: {r.text}" if r.level == "ok" else r.text
        event_id = hub.events.record_system(
            f"health_{check.id}", f"{title}: {text}" if r.level != "ok" else f"Health: {check.title}: {text}",
            data={"check": check.id, "level": r.level, "was": was},
        )
        snoozed = "all" in hub.alerts.active_snoozes(now)
        enabled = [t.name for t in doc.system.alert_targets if t.enabled]
        targets = [t for t in (cfg.targets or enabled) if t in enabled] if cfg.external else []
        if snoozed:
            deliveries: list[dict[str, Any]] = []
        elif targets and hub.alerts.external_sent_last_hour(now) + len(targets) > doc.system.alerts.max_per_hour:
            deliveries = [{"target": t, "state": "skipped", "attempts": 0, "error": "rate_limit", "at": int(now)} for t in targets]
        else:
            deliveries = [{"target": t, "state": "pending", "attempts": 0, "error": None, "at": None} for t in targets]
        pending = any(d["state"] == "pending" for d in deliveries)
        cur = self.db.execute(
            "INSERT OR IGNORE INTO alerts (event_id, rule_id, camera_id, ts, created_at, fired, reason, label, title, still_id, "
            "deliveries, next_retry_at) VALUES (?, ?, NULL, ?, ?, ?, ?, NULL, ?, NULL, ?, ?)",
            (event_id, f"health:{check.id}", now, now, 0 if snoozed else 1, "snoozed" if snoozed else None,
             title[:96], dumps(deliveries), now if pending else None),
        )
        self.announced += 1
        log.info("health: %s %s -> %s%s", check.id, was, r.level, " (snoozed)" if snoozed else "")
        if snoozed:
            return
        if pending and cur.lastrowid:
            hub.notifier.enqueue(int(cur.lastrowid))
        hub.bus.publish(messages.HealthMsg(check=check.id, level=r.level, was=was, text=text[:200], ts=int(now)))  # type: ignore[arg-type]
        # Phones (webpush.py): each person who chose the "health" kind and is not in quiet hours. Tag health:<check>,
        # so the recovery replaces the problem on the phone. Not tied to `external` (that is the Apprise targets).
        people = getattr(hub, "webpush", None)
        if people is not None:
            try:
                people.health(check.id, title, text, now)
            except Exception:
                log.exception("health: web push for %s failed", check.id)

    def _prune(self, now: float) -> None:
        if now - self._pruned_at < PRUNE_EVERY_S:
            return
        self._pruned_at = now
        try:
            self.db.execute("DELETE FROM push_marks WHERE ts < ?", (now - MARKS_KEEP_DAYS * 86400,))
            # health alerts whose system event retention removed (alerts rows otherwise follow their event)
            self.db.execute("DELETE FROM alerts WHERE rule_id LIKE 'health:%' AND event_id NOT IN (SELECT id FROM events)")
        except Exception:
            log.exception("health: pruning failed")

    async def run_forever(self) -> None:
        await self._sleep(self.first_run_s)
        while True:
            try:
                self.evaluate()
            except asyncio.CancelledError:
                raise
            except Exception:
                log.exception("health: a round failed")
            await self._sleep(self.every_s)

    async def _sleep(self, seconds: float) -> None:
        self._wake.clear()
        try:
            await asyncio.wait_for(self._wake.wait(), timeout=seconds)
        except TimeoutError:
            pass
