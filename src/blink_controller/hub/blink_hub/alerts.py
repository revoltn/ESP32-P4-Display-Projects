"""Alert rules and what they do (N1 design 1.3, FR-ALERT-02, -04, -09, -10, -11).

``evaluate`` and ``hold_reason`` are pure: a rule and the facts of one event in, a verdict out.
``AlertService`` is the pipeline's last stage: it reads the event, asks each enabled rule, writes one
``alerts`` row per (event, rule) that matched, and queues one ``alert`` message and the external
sends.

For each event and each enabled rule of severity ``alert``:

1. Match: camera, kind, labels (no analysis = no match), required zones (a counted detection's
   bottom-centre inside an ``include`` polygon), schedule at the event's local time (windows may
   run past midnight), armed state (unknown passes). Any match sets the event's severity to ``alert``.
2. Idempotent: an existing (event, rule) row ends processing. A rule that newly matches on a re-run,
   when other rules already acted on the event, is the ``severity_upgrade`` case.
3. Held back, first reason wins, stored with ``fired = 0``: ``backlog`` (older than ``max_age_s``),
   ``snoozed``, ``press_dedupe`` (a clip that follows a doorbell press heard through Blink's push channel
   within ``PRESS_WINDOW_S``, when the detector found nothing to add: the press already announced it),
   ``cooldown`` (per camera) and ``cooldown_global`` (any camera), both by the event's time so clips that
   arrive out of order behave, and ``rate_limit`` (external sends only).
4. Fire: several rules on one event give one message for the displays and web pages and send to each
   target at most once.
"""

from __future__ import annotations

import asyncio
import logging
import re
import time
from dataclasses import dataclass, field
from datetime import datetime, tzinfo
from typing import Any, Callable, Sequence

from pydantic import BaseModel

from . import messages, tzrule
from .config import ConfigStore
from .config_models import AlertRuleCfg, ConfigDoc, ScheduleCfg, ZoneCfg
from .db import Database, dumps, loads
from .events import EventStore
from .media import MediaError, MediaService, still_etag
from .pipeline import ClipContext
from .zones import zones_hit

log = logging.getLogger(__name__)

DAYS = ("mon", "tue", "wed", "thu", "fri", "sat", "sun")
LABEL_ORDER = ("person", "vehicle", "animal")
LABEL_NAMES = {"person": "Person", "vehicle": "Vehicle", "animal": "Animal"}
TITLE_MAX = 96
PRESS_WINDOW_S = 90.0  # a press and the clip it starts are one visit; also the dedupe window between presses (push.py)
RATE_NOTICE_EVERY_S = 3600.0
_TOKEN = re.compile(r"\{([a-z_]+)\}")


# ---- pure: facts, matching, holding --------------------------------------------------------------


@dataclass
class Facts:
    event_id: str
    camera_id: str
    camera_name: str
    kind: str
    ts: float  # the event's time, UTC epoch
    analysis: dict[str, Any] | None
    zones: Sequence[ZoneCfg]  # this camera's
    tz: tzinfo
    armed: bool | None = None  # Blink's armed state; None = unknown, which passes


@dataclass
class Match:
    ok: bool
    why: str = ""  # which test failed, for tests and logs
    labels: list[str] = field(default_factory=list)  # kinds that matched, person first
    zones: list[str] = field(default_factory=list)  # names of the include zones that held a counted detection


def in_schedule(schedule: ScheduleCfg, local: datetime) -> bool:
    """Is ``local`` inside one of the windows? Empty = always; end before start = past midnight; equal = all day."""
    if not schedule.windows:
        return True
    day = DAYS[local.weekday()]
    yesterday = DAYS[(local.weekday() - 1) % 7]
    minutes = local.hour * 60 + local.minute
    for window in schedule.windows:
        start = int(window.start[:2]) * 60 + int(window.start[3:])
        end = int(window.end[:2]) * 60 + int(window.end[3:])
        if start == end:
            if day in window.days:
                return True
        elif start < end:
            if day in window.days and start <= minutes < end:
                return True
        else:  # the evening part belongs to the day the window starts, the morning part to the next
            if (day in window.days and minutes >= start) or (yesterday in window.days and minutes < end):
                return True
    return False


def evaluate(rule: AlertRuleCfg, facts: Facts) -> Match:
    """Does ``rule`` match this event? Nothing else is decided here."""
    if not rule.enabled or rule.severity != "alert":
        return Match(False, "off")
    if rule.cameras and facts.camera_id not in rule.cameras:
        return Match(False, "camera")
    if facts.kind not in rule.kinds:
        return Match(False, "kind")
    analysis = facts.analysis or {}
    found = analysis.get("labels") or {}  # absent when the detector was skipped: fail closed
    if rule.labels:
        labels = [k for k in LABEL_ORDER if k in rule.labels and k in found]
        if not labels:
            return Match(False, "labels")
    else:
        labels = [k for k in LABEL_ORDER if k in found]
    zone_names: list[str] = []
    if rule.required_zones:
        wanted = set(labels)
        for hit in analysis.get("hits") or []:
            if hit["k"] in wanted:
                for zone in zones_hit(hit["b"], facts.zones, rule.required_zones):
                    if zone.name not in zone_names:
                        zone_names.append(zone.name)
        if not zone_names:
            return Match(False, "zones")
    if not in_schedule(rule.schedule, datetime.fromtimestamp(facts.ts, tz=facts.tz)):
        return Match(False, "schedule")
    if rule.armed != "any" and facts.armed is not None and facts.armed != (rule.armed == "armed"):
        return Match(False, "armed")
    return Match(True, "", labels, zone_names)


def parse_until(text: str | None, tz: tzinfo) -> float | None:
    """An ISO 8601 time as epoch seconds; a time without a zone is local. None when absent or unreadable."""
    if not text:
        return None
    try:
        parsed = datetime.fromisoformat(text.replace("Z", "+00:00"))
    except ValueError:
        return None
    return (parsed if parsed.tzinfo else parsed.replace(tzinfo=tz)).timestamp()


def cooldown_hit(fired_at: Sequence[float], ts: float, window_s: float) -> bool:
    """Did an alert fire within ``window_s`` of ``ts``, before or after it? (Clips arrive out of order.)"""
    return window_s > 0 and any(abs(ts - t) < window_s for t in fired_at)


def hold_reason(
    rule: AlertRuleCfg, *, ts: float, now: float, max_age_s: float, snoozed: bool,
    fired_camera: Sequence[float], fired_global: Sequence[float], external: bool, rate_limited: bool,
    press_covers: bool = False,
) -> str | None:
    """Why a matched rule does not fire, first hit wins; None = fire.

    ``press_covers``: this is a clip that follows a doorbell press and the detector found nothing to add
    (no label), so the press already told everyone.
    """
    if now - ts > max_age_s:
        return "backlog"
    if snoozed:
        return "snoozed"
    if press_covers:
        return "press_dedupe"
    if cooldown_hit(fired_camera, ts, rule.cooldown_s.per_camera):
        return "cooldown"
    if cooldown_hit(fired_global, ts, rule.cooldown_s.global_):
        return "cooldown_global"
    if external and rate_limited and not rule.in_app:
        return "rate_limit"  # with in_app the displays still hear it; only the external sends are held
    return None


def render(template: str, values: dict[str, str]) -> str:
    """Substitute the fixed names. Not ``str.format``: a template cannot reach into objects."""
    return _TOKEN.sub(lambda m: values.get(m.group(1), m.group(0)), template)


def what_text(labels: Sequence[str], kind: str) -> str:
    if not labels:
        return "Doorbell" if kind == "doorbell" else "Movement"
    names = [LABEL_NAMES[k] for k in labels]
    return " and ".join([names[0], *[n.lower() for n in names[1:]]]) if len(names) > 1 else names[0]


def message_values(rule: AlertRuleCfg, facts: Facts, match: Match, base_url: str) -> dict[str, str]:
    local = datetime.fromtimestamp(facts.ts, tz=facts.tz)
    return {
        "what": what_text(match.labels, facts.kind),
        "label": match.labels[0] if match.labels else "",
        "camera": facts.camera_name,
        "camera_id": facts.camera_id,
        "zones": ", ".join(match.zones),
        "time": local.strftime("%H:%M"),
        "date": local.strftime("%Y-%m-%d"),
        "event_id": facts.event_id,
        "base_url": base_url,
        "rule": rule.name or rule.id,
    }


def clip_title(text: str) -> str:
    return text if len(text) <= TITLE_MAX else text[: TITLE_MAX - 1].rstrip() + "…"


# ---- the service ----------------------------------------------------------------------------------


class AlertService:
    name = "alerts"  # the pipeline's stage name

    def __init__(
        self, db: Database, config: ConfigStore, media: MediaService, events: EventStore, armed: Callable[[str], bool | None],
    ) -> None:
        self.db, self.config, self.media, self.events, self.armed = db, config, media, events, armed
        self.notifier: Any = None  # set by the hub: notify.Notifier
        self._tasks: set[asyncio.Task] = set()

    # ---- facts ----------------------------------------------------------------------------------

    def facts_for(self, event_id: str, doc: ConfigDoc | None = None) -> Facts | None:
        doc = doc or self.config.doc
        row = self.events.get_row(event_id)
        if row is None or row["camera_id"] is None:
            return None
        cam = doc.camera(row["camera_id"])
        return Facts(
            event_id=event_id, camera_id=row["camera_id"], camera_name=cam.name if cam else row["camera_id"], kind=row["kind"],
            ts=row["ts"], analysis=loads(row["data"], {}).get("analysis"),
            zones=[z for z in doc.system.zones if z.camera_id == row["camera_id"]],
            tz=tzrule.get_zone(doc.system.timezone), armed=self.armed(row["camera_id"]),
        )

    # ---- the stage ------------------------------------------------------------------------------

    async def run(self, ctx: ClipContext) -> None:
        doc = self.config.doc
        rules = [r for r in doc.system.alert_rules if r.enabled and r.severity == "alert"]
        if not rules:
            return
        facts = self.facts_for(ctx.event_id, doc)
        if facts is None:
            return
        outcome = self.apply(facts, rules, doc, time.time())
        if outcome is None:
            return
        message, to_send, changed = outcome
        if changed:
            ctx.publish(messages.EventUpdatedMsg(event=ctx.event_id, change="analysis"))
        if message is not None:
            ctx.publish(message)
        for alert_id in to_send:
            self.notifier.enqueue(alert_id)
        ctx.results[self.name] = {"fired": len(to_send), "message": message is not None}

    async def run_event(self, event_id: str) -> list[BaseModel]:
        """Rules for an event that has no clip (a doorbell press from push): the messages to send, in order.

        Sends to the targets are queued here; the caller publishes what is returned.
        """
        doc = self.config.doc
        rules = [r for r in doc.system.alert_rules if r.enabled and r.severity == "alert"]
        facts = self.facts_for(event_id, doc) if rules else None
        if facts is None:
            return []
        outcome = self.apply(facts, rules, doc, time.time())
        if outcome is None:
            return []
        message, to_send, changed = outcome
        out: list[BaseModel] = []
        if changed:
            out.append(messages.EventUpdatedMsg(event=event_id, change="analysis"))
        if message is not None:
            out.append(message)
        for alert_id in to_send:
            self.notifier.enqueue(alert_id)
        return out

    def apply(
        self, facts: Facts, rules: Sequence[AlertRuleCfg], doc: ConfigDoc, now: float,
    ) -> tuple[messages.AlertMsg | None, list[int], bool] | None:
        """Evaluate, write rows. Returns (message, alert ids with sends to make, anything changed), or None if nothing matched."""
        matched = [(r, m) for r in rules for m in [evaluate(r, facts)] if m.ok]
        if not matched:
            return None
        event_id = facts.event_id
        changed = self.db.execute(
            "UPDATE events SET severity='alert' WHERE id=? AND COALESCE(severity, '') <> 'alert'", (event_id,)
        ).rowcount > 0
        prior = self.db.all("SELECT rule_id, deliveries FROM alerts WHERE event_id=?", (event_id,))
        done_rules = {r["rule_id"] for r in prior}
        trigger = "severity_upgrade" if prior else "new"
        used_targets = {d["target"] for r in prior for d in loads(r["deliveries"], [])}

        cfg = doc.system.alerts
        enabled = [t.name for t in doc.system.alert_targets if t.enabled]
        snoozes = self.active_snoozes(now)
        sent = self.external_sent_last_hour(now)
        still = self.media.event_still(event_id)
        base_url = doc.webapp.public_url
        fired: list[tuple[AlertRuleCfg, Match, str]] = []
        to_send: list[int] = []
        # A clip that follows a press heard through push (spike H4) is the same visit.
        after_press = facts.kind != "doorbell" and self.events.push_press_near(facts.camera_id, facts.ts, PRESS_WINDOW_S)

        for rule, match in matched:
            if rule.id in done_rules or trigger not in rule.notify_on:
                continue
            title = clip_title(render(rule.title, message_values(rule, facts, match, base_url)))
            targets = [t for t in (rule.targets or enabled) if t in enabled] if rule.external else []
            fresh = [t for t in targets if t not in used_targets]  # each target at most once per event
            rate_limited = bool(fresh) and sent + len(fresh) > cfg.max_per_hour
            until = parse_until(rule.snooze_until, facts.tz)
            snoozed = (until is not None and until > now) or any(
                scope in snoozes for scope in ("all", f"camera:{facts.camera_id}", f"rule:{rule.id}")
            )
            reason = hold_reason(
                rule, ts=facts.ts, now=now, max_age_s=cfg.max_age_s, snoozed=snoozed,
                fired_camera=self._fired_near(rule, facts, rule.cooldown_s.per_camera, camera=True),
                fired_global=self._fired_near(rule, facts, rule.cooldown_s.global_, camera=False),
                external=bool(fresh), rate_limited=rate_limited,
                press_covers=after_press and not match.labels,
            )
            if rate_limited and reason in (None, "rate_limit"):
                self._rate_notice(now, cfg.max_per_hour)
            if reason:
                deliveries: list[dict[str, Any]] = []
            elif rate_limited:
                deliveries = [{"target": t, "state": "skipped", "attempts": 0, "error": "rate_limit", "at": int(now)} for t in fresh]
            else:
                deliveries = [{"target": t, "state": "pending", "attempts": 0, "error": None, "at": None} for t in fresh]
            pending = any(d["state"] == "pending" for d in deliveries)
            cur = self.db.execute(
                "INSERT OR IGNORE INTO alerts (event_id, rule_id, camera_id, ts, created_at, fired, reason, label, title, still_id, "
                "deliveries, next_retry_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (event_id, rule.id, facts.camera_id, facts.ts, now, 0 if reason else 1, reason,
                 match.labels[0] if match.labels else None, title, still.id if still else None, dumps(deliveries),
                 now if pending else None),
            )
            if cur.rowcount == 0:
                continue  # another run wrote it first
            changed = True
            if reason:
                log.info("alerts: rule %s matched event %s and was held back: %s", rule.id, event_id, reason)
                continue
            fired.append((rule, match, title))
            if pending:
                to_send.append(int(cur.lastrowid))
                used_targets.update(fresh)
                sent += len(fresh)

        people = getattr(self.notifier, "people", None)
        if fired and people is not None:
            # Web Push to the people who want it (webpush.py), whether the rule is in_app or external.
            try:
                people.alert_fired(facts, fired)
            except Exception:
                log.exception("alerts: web push for event %s failed", event_id)

        message = None
        first = next(((r, m, t) for r, m, t in fired if r.in_app), None)
        if first is not None:
            rule, match, title = first
            message = messages.AlertMsg(
                camera=facts.camera_id, kind=facts.kind if facts.kind in ("motion", "doorbell") else "motion",  # type: ignore[arg-type]
                ts=int(facts.ts), event=event_id, label=match.labels[0] if match.labels else None, title=title,
                still=still.id if still else None, etag=still_etag(still.id) if still else None, rule=rule.id,
            )
        return message, to_send, changed

    # ---- lookups the rules need -----------------------------------------------------------------

    def _fired_near(self, rule: AlertRuleCfg, facts: Facts, window_s: float, *, camera: bool) -> list[float]:
        if window_s <= 0:
            return []
        sql = "SELECT ts FROM alerts WHERE rule_id=? AND fired=1 AND event_id<>? AND ts > ? AND ts < ?"
        args: list[Any] = [rule.id, facts.event_id, facts.ts - window_s, facts.ts + window_s]
        if camera:
            sql += " AND camera_id=?"
            args.append(facts.camera_id)
        return [r["ts"] for r in self.db.all(sql, args)]

    def external_sent_last_hour(self, now: float) -> int:
        total = 0
        for row in self.db.all("SELECT deliveries FROM alerts WHERE fired=1 AND created_at > ?", (now - 3600,)):
            total += sum(1 for d in loads(row["deliveries"], []) if d.get("state") != "skipped")
        return total

    def _rate_notice(self, now: float, cap: int) -> None:
        """One notice per hour on every target (and one system event) when the cap first bites."""
        if now - float(self.db.get_meta("alerts_rate_notice_at", "0") or 0) < RATE_NOTICE_EVERY_S:
            return
        self.db.set_meta("alerts_rate_notice_at", str(now))
        self.events.record_system(
            "alerts_rate_limited", f"More than {cap} alerts in an hour: external notifications are held back until the hour has passed",
            data={"max_per_hour": cap},
        )
        task = asyncio.get_running_loop().create_task(self._send_notice(cap))
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)

    async def _send_notice(self, cap: int) -> None:
        for target in [t.name for t in self.config.doc.system.alert_targets if t.enabled]:
            await self.notifier.send_text(
                target, "Alerts are rate-limited",
                f"More than {cap} notifications were sent in the last hour. Further ones are held back until the hour has "
                "passed. Clips are still filed and shown in the app.",
            )

    # ---- snoozes --------------------------------------------------------------------------------

    def active_snoozes(self, now: float) -> dict[str, dict[str, Any]]:
        self.db.execute("DELETE FROM snoozes WHERE until <= ?", (now,))
        return {r["scope"]: {"scope": r["scope"], "until": r["until"], "by": r["by"], "at": r["at"]} for r in self.db.all("SELECT * FROM snoozes")}

    def snooze(self, scope: str, until: float, by: str) -> None:
        self.db.execute(
            "INSERT INTO snoozes (scope, until, by, at) VALUES (?, ?, ?, ?) "
            "ON CONFLICT(scope) DO UPDATE SET until=excluded.until, by=excluded.by, at=excluded.at",
            (scope, until, by, time.time()),
        )

    def unsnooze(self, scope: str) -> bool:
        return self.db.execute("DELETE FROM snoozes WHERE scope=?", (scope,)).rowcount > 0

    # ---- reading --------------------------------------------------------------------------------

    @staticmethod
    def alert_json(row) -> dict[str, Any]:
        return {
            "id": row["id"], "event": row["event_id"], "rule": row["rule_id"], "camera": row["camera_id"],
            "ts": int(row["ts"]), "created": int(row["created_at"]), "fired": bool(row["fired"]), "reason": row["reason"],
            "label": row["label"], "title": row["title"], "still": row["still_id"],
            "deliveries": loads(row["deliveries"], []),
            "next_retry": int(row["next_retry_at"]) if row["next_retry_at"] else None,
        }

    def list_alerts(
        self, *, limit: int, before_id: int | None = None, camera: str | None = None, fired: bool | None = None, event: str | None = None,
    ) -> list[dict[str, Any]]:
        where, args = [], []
        if before_id is not None:
            where.append("id < ?")
            args.append(before_id)
        if camera:
            where.append("camera_id = ?")
            args.append(camera)
        if fired is not None:
            where.append("fired = ?")
            args.append(1 if fired else 0)
        if event:
            where.append("event_id = ?")
            args.append(event)
        sql = "SELECT * FROM alerts" + (" WHERE " + " AND ".join(where) if where else "") + " ORDER BY id DESC LIMIT ?"
        return [self.alert_json(r) for r in self.db.all(sql, [*args, limit])]

    def last_alerts(self, now: float, window_s: float = 86400.0) -> dict[str, dict[str, Any]]:
        """Per camera, the newest alert fired in the last day: ``{event, ts, label, title}``, for the tile highlight."""
        out: dict[str, dict[str, Any]] = {}
        for r in self.db.all(
            "SELECT event_id, camera_id, ts, label, title FROM alerts WHERE fired=1 AND camera_id IS NOT NULL AND created_at > ? ORDER BY ts DESC",
            (now - window_s,),
        ):
            out.setdefault(r["camera_id"], {"event": r["event_id"], "ts": int(r["ts"]), "label": r["label"], "title": r["title"]})
        return out

    # ---- composing a send -----------------------------------------------------------------------

    async def compose(self, row) -> tuple[str, str, Any]:
        """(title, body, attachment path or None) for an alert row about to be sent."""
        title = row["title"]
        doc = self.config.doc
        if str(row["rule_id"]).startswith("health:"):  # a health alert (health.py): the sentence, and where to look
            event = self.events.get_row(row["event_id"])
            body = (event["message"] if event is not None and event["message"] else title)
            return title, body + (f"\n{doc.webapp.public_url}/system#health" if doc.webapp.public_url else ""), None
        rule = next((r for r in doc.system.alert_rules if r.id == row["rule_id"]), None)
        facts = self.facts_for(row["event_id"], doc)
        if rule is None or facts is None:
            return title, title, None
        match = evaluate(rule, facts)
        if not match.ok:  # the rule changed since; describe what the detector found
            found = (facts.analysis or {}).get("labels") or {}
            match = Match(True, "", [k for k in LABEL_ORDER if k in found], [])
        values = message_values(rule, facts, match, doc.webapp.public_url)
        body = render(rule.body, values)
        if doc.webapp.public_url:
            body += "\n" + render(rule.link, values)
        attach = None
        # A press from push goes out as text at once; its picture is a follow-up of its own (doorbell_shot.py).
        if rule.attach == "best_still" and facts.kind != "doorbell":
            still = self.media.event_still(row["event_id"])
            if still is not None:
                analysis = facts.analysis or {}
                best = (analysis.get("best") or {}).get("f")
                boxes = [h["b"] for h in analysis.get("hits") or [] if h.get("f") == best] if best is not None else []
                try:
                    attach = await asyncio.to_thread(self.media.alert_image, still, boxes)
                except MediaError as exc:
                    log.warning("alerts: no picture for event %s: %s", row["event_id"], exc)
        return title, body, attach

    def describe(self, now: float | None = None) -> dict[str, Any]:
        now = time.time() if now is None else now
        cfg = self.config.doc.system.alerts
        sent = self.external_sent_last_hour(now)
        return {"max_per_hour": cfg.max_per_hour, "sent_last_hour": sent, "limited": sent >= cfg.max_per_hour}
