"""Blink push events (spike H4): the hub's side.

Two switches must both be on, or nothing here does anything: ``system.push_events`` in the configuration
and ``BLINK_HUB_PUSH=1`` in the environment. Then the hub

1. starts the child process ``python -m blink_push`` (talks to Google only; length-prefixed JSON over its
   stdin/stdout, the same framing as the detector's worker),
2. makes the ONE call to Blink that push needs, itself, with its own client: bind the child's registration
   token to the hub's sign-in (``blink.push_register``), once per token (a hash of the bound token is kept
   in ``<data>/push/bound.json``; the token itself is kept in memory only),
3. turns each push into events and messages: a doorbell press becomes an event (kind ``doorbell``, source
   ``push``) and a ``doorbell`` message to displays and web pages, then goes through the alert rules like
   any event; motion is counted, reported on the System page and sent as a quiet ``motion`` message (see
   below),
4. sends the receipts Blink asks for (``blink.push_acknowledge``).

Since plan 5.1 / 5.2: after a press's alert rules are started, ``on_press`` asks for the press's picture
(doorbell_shot.py); every accepted motion push and press is kept as a push mark, and Blink's
``local_storage_usb_removed`` / ``..._inserted`` pushes go to ``on_drive`` (health.py).

Nothing in here may affect clip filing, detection or alerts: every failure is caught, shown as the push
state (``off | registering | connected | reconnecting | error`` and a reason) and journaled once.

De-duplication (chosen 2026-11-28):

- Google redelivers: the child drops a push whose id it has seen (persisted, last 1000) and reports it
  as ``dup``; the hub sends no receipt and makes no event for it.
- One visit, several pushes: a press for a camera within ``PRESS_WINDOW_S`` (90 s) of an accepted press
  for the same camera makes no new event, message or alert (counted as ``deduped``). The check reads the
  events table, so it also holds across a restart.
- A press and the clip it starts: the clip is filed 30-45 s later as an ordinary ``motion`` event (never a
  second doorbell). The alert stage holds back its any-movement alert as ``press_dedupe`` (stored with the
  reason, see ``alerts.py``); a clip whose detector found a person, vehicle or animal still announces,
  because that is new information, with the clip's own picture.

Motion pushes are never announced (no event, no banner, no chime, no wake: for raw motion that would happen
hundreds of times a day, design n1 section 3). Since 2026-11-28 each accepted one also becomes a short ``motion``
message (camera, ts) to displays and web pages: the tile gets a quiet green border and a "Movement" note for the
camera's motion highlight time (FR-SUM-13, FR-WEB-17, FR-PUSH-05). The hub

- sends nothing for a camera whose ``highlights.motion`` is off (the push is still counted),
- sends nothing for a camera within ``MOTION_PRESS_S`` (30 s) of a doorbell press there (the press already marks
  the tile with the same green),
- sends at most one message per camera per ``MOTION_GAP_S`` (5 s); a later push restarts the viewers' timer.

They are also counted, and the newest are listed on the System page with how long after Blink stamped them they
reached the hub.
"""

from __future__ import annotations

import asyncio
import hashlib
import json
import logging
import os
import subprocess
import sys
import time
from collections import Counter, deque
from pathlib import Path
from typing import Any

from blink_push.wire import read_message, write_message

from . import messages, sm2
from .alerts import PRESS_WINDOW_S
from .blink import BlinkClient, BlinkUnavailable
from .config import ConfigStore
from .events import EventStore
from .health import record_push_mark
from .settings import Settings

log = logging.getLogger(__name__)

MAX_EVENT_AGE_S = 120.0
MAX_FUTURE_S = 30.0
BIND_RETRY_S = (300.0, 900.0, 3600.0)
RESTART_DELAY_S = 5.0  # first wait before the child is started again (doubles to 300 s; tests shorten it)
RECENT = 12
MOTION_GAP_S = 5.0  # at most one `motion` message per camera in this many seconds
MOTION_PRESS_S = 30.0  # no `motion` message this close to a doorbell press at the same camera
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


class PushService:
    def __init__(
        self, settings: Settings, config: ConfigStore, events: EventStore, bus: Any, alerts: Any, blink: BlinkClient,
        *, command: list[str] | None = None,
    ) -> None:
        self.settings, self.config, self.events, self.bus, self.alerts, self.blink = settings, config, events, bus, alerts, blink
        self._command = command  # tests run a stand-in child; normally None
        self._proc: subprocess.Popen | None = None
        self._wake = asyncio.Event()
        self._bind_task: asyncio.Task | None = None
        self._ack_task: asyncio.Task | None = None
        self._acks: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=64)
        self._token: str | None = None
        self.state = "off"
        self.detail = ""
        self.since: float | None = None
        self.child_state = "stopped"
        self.child_detail = ""
        self.bound: bool | None = None
        self.bind_error: str | None = None
        self.bind_source: str | None = None
        self.last_push_at: float | None = None
        self.counts: Counter[str] = Counter()
        self.rejected: Counter[str] = Counter()
        self.other: Counter[str] = Counter()
        self.recent: deque[dict[str, Any]] = deque(maxlen=RECENT)
        self.last_motion: dict[str, float] = {}
        self._motion_sent: dict[str, float] = {}  # camera -> monotonic time of the last `motion` message
        self._first: set[str] = set()
        self._rule_tasks: set[asyncio.Task] = set()
        self._journaled: set[str] = set()
        # Set by the hub: a press's picture (doorbell_shot.py) and the drive state from Blink's storage pushes (health.py).
        self.on_press: Any = None  # (event_id, camera_id, ts, the press's alert-rules task) -> None
        self.on_drive: Any = None  # ("removed" | "inserted", ts) -> None

    # ---- the two switches --------------------------------------------------------------------------

    def enabled(self) -> bool:
        """Both switches on. This is also the guard's gate for the two Blink paths."""
        return bool(self.settings.push and self.config.doc.system.push_events)

    def switches(self) -> dict[str, bool]:
        return {"config": bool(self.config.doc.system.push_events), "env": bool(self.settings.push)}

    def wake(self) -> None:
        """The configuration changed: look at the switches now."""
        self._wake.set()

    # ---- state -------------------------------------------------------------------------------------

    def _set(self, state: str, detail: str = "") -> None:
        if state != self.state or detail != self.detail:
            if state != self.state:
                self.since = time.time()
            log.info("push: %s%s", state, f" ({detail})" if detail else "")
            before = self.state
            self.state, self.detail = state, detail
            if state == "connected" and before != "connected":
                self._journal_once("push_connected", "Blink push is connected: pushes can arrive", key="connected")
            elif state == "error":
                self._journal_once("push_error", f"Blink push: {detail}", key=f"error:{detail}")
            if state != "error":
                self._journaled = {k for k in self._journaled if not k.startswith("error:")}

    def _journal_once(self, code: str, text: str, *, key: str) -> None:
        if key in self._journaled:
            return
        self._journaled.add(key)
        try:
            self.events.record_system(code, text[:300])
        except Exception:
            log.exception("push: could not journal %s", code)

    def _derive(self) -> None:
        if not self.enabled():
            sw = self.switches()
            missing = [n for n, on in (("system.push_events", sw["config"]), ("BLINK_HUB_PUSH", sw["env"])) if not on]
            self._set("off", "switched off: " + " and ".join(missing) + " not set")
        elif self.bind_error:
            self._set("error", self.bind_error)
        elif self.child_state == "error":
            self._set("error", self.child_detail or "the push connection keeps failing")
        elif self.child_state == "reconnecting":
            self._set("reconnecting", self.child_detail)
        elif self.child_state == "connected" and self.bound:
            self._set("connected")
        elif self.child_state == "connected":
            self._set("registering", "waiting to register with Blink")
        else:
            self._set("registering", self.child_detail)

    # ---- the supervisor ----------------------------------------------------------------------------

    async def run_forever(self) -> None:
        delay = RESTART_DELAY_S
        while True:
            if not self.enabled():
                self.child_state, self.bound, self.bind_error, self._token = "stopped", None, None, None
                self._derive()
                self._wake.clear()
                try:
                    await asyncio.wait_for(self._wake.wait(), timeout=2.0)
                except TimeoutError:
                    pass
                continue
            started = time.monotonic()
            try:
                await self._session()
            except asyncio.CancelledError:
                raise
            except Exception:  # push never takes the hub down
                log.exception("push: the supervisor failed")
                self.child_state, self.child_detail = "error", "unexpected error; see the hub log"
            if time.monotonic() - started > 60:
                delay = RESTART_DELAY_S
            self._derive()
            if self.enabled():
                await asyncio.sleep(delay)
                delay = min(300.0, delay * 2)

    def _spawn(self) -> subprocess.Popen:
        cmd = self._command or [sys.executable, "-m", "blink_push", "--state-dir", str(self.settings.push_dir)]
        self.settings.push_dir.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(self.settings.push_dir, 0o700)
        except OSError:
            pass
        return subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, creationflags=_NO_WINDOW)

    async def _session(self) -> None:
        try:
            proc = await asyncio.to_thread(self._spawn)
        except OSError as exc:
            self.child_state, self.child_detail = "error", f"cannot start the push process: {type(exc).__name__}"
            return
        self._proc = proc
        self.child_state, self.child_detail = "registering", ""
        self._ack_task = asyncio.create_task(self._ack_worker(), name="push-acks")
        watcher = asyncio.create_task(self._watch_switches(), name="push-switches")
        stdout = proc.stdout
        assert stdout is not None
        loop = asyncio.get_running_loop()
        try:
            while True:
                try:
                    msg = await loop.run_in_executor(None, read_message, stdout)
                except (OSError, ValueError):
                    msg = None
                if msg is None:
                    if self.enabled():
                        self.child_state = "error"
                        self.child_detail = "the push process stopped; restarting"
                    return
                try:
                    self._handle(msg)
                except Exception:
                    log.exception("push: a message from the child could not be handled")
        finally:
            watcher.cancel()
            for task in (self._ack_task, self._bind_task):
                if task is not None:
                    task.cancel()
            await asyncio.gather(watcher, *(t for t in (self._ack_task, self._bind_task) if t is not None), return_exceptions=True)
            self._ack_task = self._bind_task = None
            await asyncio.to_thread(self._kill)
            self._token = None
            self.bound = None

    async def _watch_switches(self) -> None:
        while self.enabled():
            await asyncio.sleep(1.0)
        await asyncio.to_thread(self._kill)  # unblocks the reader

    def _kill(self) -> None:
        proc, self._proc = self._proc, None
        if proc is None:
            return
        try:
            if proc.poll() is None and proc.stdin is not None:
                try:
                    write_message(proc.stdin, {"op": "quit"})
                except OSError:
                    pass
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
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
            proc.kill()

    async def stop(self) -> None:
        for task in (self._ack_task, self._bind_task):
            if task is not None:
                task.cancel()
        await asyncio.to_thread(self._kill)

    # ---- messages from the child -------------------------------------------------------------------

    def _handle(self, msg: dict[str, Any]) -> None:
        kind = msg.get("t")
        if kind == "status":
            self.child_state = str(msg.get("state", ""))
            self.child_detail = str(msg.get("detail", ""))[:160]
            self._derive()
        elif kind == "token":
            token = msg.get("token")
            if isinstance(token, str) and token and token != self._token:
                self._token = token
                if self._bind_task is not None:
                    self._bind_task.cancel()
                self._bind_task = asyncio.create_task(self._bind(token), name="push-bind")
        elif kind == "push":
            self._on_push(msg)

    # ---- binding the token to the Blink sign-in (the one call) --------------------------------------------

    def _bound_file(self) -> Path:
        return self.settings.push_dir / "bound.json"

    def _bound_marker(self, token: str) -> dict[str, str]:
        ctx = self.blink.push_context()
        return {
            "token_sha": hashlib.sha256(token.encode()).hexdigest(),
            "account_sha": hashlib.sha256(str(ctx.get("account_id")).encode()).hexdigest(),
        }

    def _already_bound(self, token: str) -> bool:
        try:
            return json.loads(self._bound_file().read_text(encoding="utf-8")) == self._bound_marker(token)
        except (OSError, ValueError):
            return False

    def _save_bound(self, token: str) -> None:
        path = self._bound_file()
        tmp = path.with_name(".bound.json.tmp")
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as out:
            json.dump(self._bound_marker(token), out)
        os.replace(tmp, path)

    async def _bind(self, token: str) -> None:
        attempt = 0
        while self.enabled():
            if self.blink.state != "ok":
                self.bind_error = None
                self.bound = False
                self._derive()
                await asyncio.sleep(5.0)
                continue
            if await asyncio.to_thread(self._already_bound, token):
                self.bound, self.bind_error = True, None
                self._derive()
                return
            try:
                info = await self.blink.push_register(token, self.settings.push_client_id)
            except BlinkUnavailable as exc:
                self.bound, self.bind_error = False, str(exc)[:300]
                self._derive()
                if exc.reason == "not_allowed":
                    return
                await asyncio.sleep(BIND_RETRY_S[min(attempt, len(BIND_RETRY_S) - 1)])
                attempt += 1
                continue
            self.bind_source = info.get("source")
            await asyncio.to_thread(self._save_bound, token)
            self.bound, self.bind_error = True, None
            self._journal_once("push_registered", "Blink push: this hub is registered with Blink for push notifications", key="registered")
            self._derive()
            return

    # ---- receipts ----------------------------------------------------------------------------------

    async def _ack_worker(self) -> None:
        while True:
            receipt = await self._acks.get()
            try:
                await self.blink.push_acknowledge(receipt, self.settings.push_client_id)
                self.counts["acked"] += 1
            except BlinkUnavailable as exc:
                self.counts["ack_failed"] += 1
                log.info("push: receipt not sent: %s", exc.reason)
            except Exception:
                self.counts["ack_failed"] += 1
                log.exception("push: receipt failed")
            finally:
                self._acks.task_done()

    # ---- one push ----------------------------------------------------------------------------------

    def _note(self, kind: str, camera: str | None, age: float | None, outcome: str) -> None:
        self.recent.appendleft({"at": int(time.time()), "kind": kind, "camera": camera, "age_s": None if age is None else round(age, 1), "outcome": outcome})

    def _on_push(self, msg: dict[str, Any]) -> None:
        now = time.time()
        self.last_push_at = now
        if msg.get("reject"):
            self.rejected[str(msg["reject"])] += 1
            self._note("?", None, None, f"rejected: {msg['reject']}")
            log.info("push: a push was rejected before the hub saw it: %s", str(msg["reject"])[:60])
            return
        if msg.get("dup"):
            self.counts["redelivered"] += 1
            log.info("push: a redelivered push was dropped (%s/%s)", str(msg.get("category") or "?")[:30], str(msg.get("event_type") or "?")[:30])
            return
        receipt = msg.get("receipt")
        if isinstance(receipt, dict):
            try:
                self._acks.put_nowait(receipt)
            except asyncio.QueueFull:
                self.counts["ack_failed"] += 1
        kind = msg.get("kind")
        if kind not in ("doorbell_press", "camera_motion"):
            label = f"{msg.get('category') or '?'}/{msg.get('event_type') or '?'}"[:60]
            self.other[label] += 1
            outcome = self._drive(msg, now)
            self._note(label, None, None, outcome or "not a press or motion")
            log.info("push: another kind of push (%s)%s", label, f": {outcome}" if outcome else "")
            return
        sent = msg.get("sent")
        age = None if not isinstance(sent, (int, float)) else now - float(sent)
        ok, camera_id, why = self._resolve(msg, kind)
        if not ok or camera_id is None:
            self.rejected[why] += 1
            self._note(kind, None, age, f"rejected: {why}")
            log.info("push: a %s push was not used: %s", kind, why)
            return
        if age is None:
            reason = "missing_timestamp"
        elif age > MAX_EVENT_AGE_S:
            reason = "stale"
        elif age < -MAX_FUTURE_S:
            reason = "future_timestamp"
        else:
            reason = ""
        if reason:
            self.rejected[reason] += 1
            self._note(kind, camera_id, age, f"rejected: {reason}")
            log.info("push: a %s push at %s was not used: %s", kind, camera_id, reason)
            return
        assert isinstance(sent, (int, float))
        if kind == "camera_motion":
            self.counts["camera_motion"] += 1
            self.last_motion[camera_id] = float(sent)
            record_push_mark(self.events.db, camera_id, float(sent), "motion")
            outcome = self._motion(camera_id, float(sent))
            self._note(kind, camera_id, age, outcome)
            log.info("push: motion at %s, %.1f s after Blink stamped it (%s) [%s]", camera_id, age, outcome, str(msg.get("event_type") or "?")[:30])
            if "motion" not in self._first:
                self._first.add("motion")
                self.events.record_system("push_first_motion", f"First motion push heard (camera {camera_id}, {age:.1f} s after Blink stamped it)", camera_id=camera_id)
            return
        self._press(camera_id, float(sent), age, msg)

    def _motion(self, camera_id: str, sent: float) -> str:
        """Maybe send the quiet ``motion`` message for this push. Returns what happened, for the System page."""
        cfg = next((c for c in self.config.doc.system.cameras if c.id == camera_id), None)
        if cfg is None or not cfg.highlights.motion.on:
            self.counts["motion_off"] += 1
            return "counted (movement highlight is off for this camera)"
        if self.events.push_press_near(camera_id, sent, MOTION_PRESS_S):
            self.counts["motion_after_press"] += 1
            return "counted (a doorbell press just marked this tile)"
        now = time.monotonic()
        last = self._motion_sent.get(camera_id)
        if last is not None and now - last < MOTION_GAP_S:
            self.counts["motion_rate_limited"] += 1
            return "counted (a movement message went out less than 5 s ago)"
        self._motion_sent[camera_id] = now
        self.counts["motion_sent"] += 1
        self.bus.publish(messages.MotionMsg(camera=camera_id, ts=int(sent)))
        return "counted and sent to the tiles"

    def _press(self, camera_id: str, sent: float, age: float, msg: dict[str, Any]) -> None:
        if self.events.push_press_near(camera_id, sent, PRESS_WINDOW_S):
            self.counts["deduped"] += 1
            self._note("doorbell_press", camera_id, age, "deduped (a press for this camera in the last 90 s)")
            log.info("push: a press at %s was already announced; not repeated", camera_id)
            return
        self.counts["doorbell_press"] += 1
        event_id = self.events.record_push_event(
            camera_id=camera_id, kind="doorbell", ts=sent,
            data={"push": {"category": msg.get("category"), "event_type": msg.get("event_type"), "delay_s": round(age, 1)}},
        )
        self.bus.publish(messages.DoorbellMsg(camera=camera_id, ts=int(sent), event=event_id))
        people = getattr(getattr(self.alerts, "notifier", None), "people", None)
        if people is not None:  # Web Push to the phones (webpush.py); the alert for the same press is not sent twice
            try:
                cam = self.config.doc.camera(camera_id)
                people.press(camera_id, cam.name if cam else camera_id, event_id, sent)
            except Exception:
                log.exception("push: web push for a press failed")
        self._note("doorbell_press", camera_id, age, "announced")
        log.info("push: doorbell press at %s, %.1f s after Blink stamped it (event %s)", camera_id, age, event_id)
        if "press" not in self._first:
            self._first.add("press")
            self.events.record_system("push_first_press", f"First doorbell press heard (camera {camera_id}, {age:.1f} s after Blink stamped it)", camera_id=camera_id)
        task = asyncio.create_task(self._alert_rules(event_id), name="push-rules")
        self._rule_tasks.add(task)
        task.add_done_callback(self._rule_tasks.discard)
        record_push_mark(self.events.db, camera_id, sent, "press")
        if self.on_press is not None:  # the picture follows the text alert; it never holds it up (plan 5.1)
            try:
                self.on_press(event_id, camera_id, sent, task)
            except Exception:
                log.exception("push: the press picture could not be started")

    def _drive(self, msg: dict[str, Any], now: float) -> str | None:
        """Blink's ``local_storage_usb_removed`` / ``..._inserted`` pushes become the drive state (health watch)."""
        event_type = str(msg.get("event_type") or "").lower()
        state = "removed" if event_type.endswith("usb_removed") else "inserted" if event_type.endswith("usb_inserted") else None
        if state is None or self.on_drive is None:
            return None
        theirs, mine = msg.get("account_id"), self.blink.push_context().get("account_id")
        if theirs is not None and mine is not None and str(theirs) != str(mine):
            return "ignored (another account)"
        sent = msg.get("sent")
        try:
            self.on_drive(state, float(sent) if isinstance(sent, (int, float)) else now)
        except Exception:
            log.exception("push: the drive state could not be stored")
            return None
        return f"drive {state}"

    async def _alert_rules(self, event_id: str) -> None:
        """Rules and targets for the press, like any event. A failure here costs the extra alert only."""
        try:
            for message in await self.alerts.run_event(event_id):
                self.bus.publish(message)
        except Exception:
            log.exception("push: the alert rules failed for a press")

    # ---- which camera ------------------------------------------------------------------------------

    def _resolve(self, msg: dict[str, Any], kind: str) -> tuple[bool, str | None, str]:
        ctx = self.blink.push_context()
        for field, mine in (("account_id", ctx.get("account_id")), ("tier", ctx.get("tier"))):
            theirs = msg.get(field)
            if theirs is not None and mine is not None and str(theirs) != str(mine):
                return False, None, "account_mismatch" if field == "account_id" else "region_mismatch"
        cams = self.blink.cameras()
        if not cams:
            return False, None, "no_camera_list"
        info = msg.get("camera") or {}
        network = info.get("network_id")
        wanted = {v for v in (info.get("camera_id"), info.get("device_id")) if v}
        found = [c for c in cams if not network or c.key.startswith(f"{network}_")]
        if wanted:
            found = [c for c in found if c.key.rsplit("_", 1)[-1] in wanted]
        elif info.get("camera_name"):
            found = [c for c in found if sm2.match_key(c.name) == sm2.match_key(info["camera_name"])]
        else:
            return False, None, "missing_device_identity"
        if kind == "doorbell_press":
            found = [c for c in found if c.kind == "doorbell"]
        if len(found) != 1:
            return False, None, "ambiguous_device" if found else "device_not_found"
        cam = found[0]
        for cc in self.config.doc.system.cameras:
            if cc.blink_id == cam.key or sm2.match_key(cc.blink_name or cc.name) == sm2.match_key(cam.name):
                return True, cc.id, "matched"
        return False, None, "camera_not_in_config"

    # ---- for the System page -----------------------------------------------------------------------

    def describe(self) -> dict[str, Any]:
        now = time.time()
        self._derive()
        ctx = self.blink.push_context()
        return {
            "state": self.state,
            "detail": self.detail,
            "switches": self.switches(),
            "since": None if self.since is None else int(self.since),
            "bound": self.bound,
            "last_push_age_s": None if self.last_push_at is None else int(now - self.last_push_at),
            "counts": {
                "doorbell_press": self.counts["doorbell_press"], "camera_motion": self.counts["camera_motion"],
                "deduped": self.counts["deduped"], "redelivered": self.counts["redelivered"],
                "motion_sent": self.counts["motion_sent"], "motion_rate_limited": self.counts["motion_rate_limited"],
                "motion_after_press": self.counts["motion_after_press"], "motion_off": self.counts["motion_off"],
                "acked": self.counts["acked"], "ack_failed": self.counts["ack_failed"],
                "other": dict(self.other), "rejected": dict(self.rejected),
            },
            "client_id": {
                "setting": self.settings.push_client_id, "used": self.bind_source,
                "header_shape": ctx.get("header_shape"), "account_shape": ctx.get("account_shape"), "same": ctx.get("same"),
            },
            "recent": list(self.recent),
        }
