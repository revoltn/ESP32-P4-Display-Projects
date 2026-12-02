"""A doorbell press with a picture (plan 5.1, FR-PUSH-08 to -12).

A press heard through Blink push (push.py ``_press``) is announced at once, as text: the alert rules run and their
sends are queued before anything here waits for Blink. Then, with ``system.doorbell.snapshot`` on (the default):

1. **Snapshot.** The hub asks the doorbell for a new thumbnail: ``BlinkClient.snapshot`` (``CloudBlink``: one
   ``POST .../doorbells/{id}/thumbnail`` command, then the command poll and up to six home-screen reads until the
   picture changes, then the JPEG download; the same call as the "Refresh" button). It goes through the same gate as
   that button: at most one per camera per ``system.snapshots.on_request_min_gap_s`` (shared with the button, in
   ``hub.snapshot_requests``), never while Blink's state is not ok, never while a live view of that camera is open.
2. **Picture follow-up.** When the picture arrives (within ``snapshot_timeout_s``) it becomes the press event's
   still and thumbnail and the camera's latest picture (``still`` message), pages are told (``event_updated``
   ``stills``: the toast shows it), and every alert of the press that went to an external target gets ONE more
   delivery per target, ``kind: "picture"``, in the same row's delivery records: a second message titled
   "<alert title> - picture" with the picture attached. Apprise cannot edit or thread a message it sent, so a second
   message it is.
3. **Fallback.** When Blink refuses (busy recording, live view, signed out, the gap) or times out, the press waits for
   its clip: the first clip at that camera that starts within ``clip_window_s`` after the press (this module is also
   the pipeline's last stage) is linked to it both ways (``data.press_event`` on the clip's event, ``picture.clip_event``
   on the press) and its best frame is sent as the picture. A snapshot that arrives after its timeout is used when no
   clip frame was sent yet; otherwise it only becomes the camera's latest picture.
4. **Once.** The press's ``data.picture.state`` goes to ``sent`` exactly once (under a lock, in the database), so a
   press never gets two picture follow-ups. A second press while a snapshot is on its way shares it; a second press
   inside the gap reuses the last press picture (a copy, so deleting one event never takes the other's file).

What happened is kept on the press (``data.picture``: state, source, reason, arrived_s, still, clip_event) and
journaled as ``doorbell_picture`` system events. Nothing here can hold up the press alert or clip filing: every
failure is caught and journaled.
"""

from __future__ import annotations

import asyncio
import logging
import time
from collections import Counter
from datetime import datetime
from typing import Any

from . import messages, tzrule
from .alerts import clip_title
from .blink import BlinkUnavailable
from .config_models import DoorbellCfg
from .db import dumps, loads
from .media import MediaError, still_etag
from .pipeline import ClipContext

log = logging.getLogger(__name__)

PICTURE = "picture"  # the delivery kind of a follow-up
CLIP_EARLY_S = 30.0  # a clip may be stamped this much before the press it belongs to (clocks differ)
STALE_REQUEST_S = 30.0  # a request older than its timeout plus this, found by a clip, was lost (hub restart)


class DoorbellShots:
    name = "doorbell"  # the pipeline stage: links a press's clip and may use its frame

    def __init__(self, hub: Any) -> None:
        self.hub = hub
        self._lock = asyncio.Lock()
        self._inflight: dict[str, asyncio.Future] = {}  # camera -> still id (or None) of the snapshot on its way
        self._recent: dict[str, tuple[float, str]] = {}  # camera -> (monotonic time, still id) of the last press picture
        self.counts: Counter[str] = Counter()
        self.timeout_override: float | None = None  # tests

    def cfg(self) -> DoorbellCfg:
        return self.hub.config.doc.system.doorbell

    def timeout_s(self) -> float:
        return self.timeout_override if self.timeout_override is not None else float(self.cfg().snapshot_timeout_s)

    def describe(self) -> dict[str, Any]:
        return {"snapshot": self.cfg().snapshot, "counts": dict(self.counts)}

    def _spawn(self, coro, name: str) -> None:
        task = asyncio.get_running_loop().create_task(coro, name=name)
        self.hub._side_tasks.add(task)
        task.add_done_callback(self.hub._side_tasks.discard)

    # ---- the press's record ---------------------------------------------------------------------------

    def picture(self, event_id: str) -> dict[str, Any] | None:
        row = self.hub.db.one("SELECT data FROM events WHERE id=?", (event_id,))
        return None if row is None else (loads(row["data"], {}).get("picture") or {})

    def _update(self, event_id: str, **changes: Any) -> dict[str, Any] | None:
        with self.hub.db.transaction() as conn:
            row = conn.execute("SELECT data FROM events WHERE id=?", (event_id,)).fetchone()
            if row is None:
                return None
            data = loads(row["data"], {})
            pic = data.get("picture") or {}
            pic.update(changes)
            data["picture"] = pic
            conn.execute("UPDATE events SET data=? WHERE id=?", (dumps(data), event_id))
        return pic

    def _journal(self, event_id: str, camera_id: str, text: str, **data: Any) -> None:
        cam = self.hub.config.doc.camera(camera_id)
        try:
            self.hub.events.record_system(
                "doorbell_picture", f"Doorbell press at {cam.name if cam else camera_id}: {text}",
                camera_id=camera_id, data={"event": event_id, **data},
            )
        except Exception:
            log.exception("doorbell: could not journal")

    # ---- a press ----------------------------------------------------------------------------------------

    def on_press(self, event_id: str, camera_id: str, ts: float, rules: asyncio.Task | None = None) -> None:
        """Called by push.py right after the press's text alert was started. Never raises, never waits."""
        if not self.cfg().snapshot:
            self._update(event_id, state="off")
            return
        self._spawn(self._run(event_id, camera_id, rules), name=f"doorbell-picture-{camera_id}")

    async def _run(self, event_id: str, camera_id: str, rules: asyncio.Task | None) -> None:
        try:
            await self._press(event_id, camera_id, rules)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            log.exception("doorbell: the picture for %s failed", event_id)
            self._journal(event_id, camera_id, f"no picture ({type(exc).__name__})")

    async def _press(self, event_id: str, camera_id: str, rules: asyncio.Task | None) -> None:
        hub = self.hub
        t0 = time.monotonic()
        # A snapshot asked for by an earlier press is on its way: this press shares it.
        shared = self._inflight.get(camera_id)
        if shared is not None and not shared.done():
            self._update(event_id, state="requested", requested_at=time.time(), shared=True)
            still_id = await asyncio.shield(shared)
            if still_id:
                await self._offer(event_id, camera_id, still_id, "reused", copy=True, rules=rules)
            else:
                await self._fallback(event_id, camera_id, "the snapshot for the press just before failed", rules)
            return
        gap = hub.config.doc.system.snapshots.on_request_min_gap_s
        last = hub.snapshot_requests.get(camera_id)
        if last is not None and t0 - last < gap:
            reuse = self._reusable(camera_id, gap)
            if reuse is not None:
                await self._offer(event_id, camera_id, reuse, "reused", copy=True, rules=rules)
            else:
                await self._fallback(event_id, camera_id, f"min_gap: a snapshot of this camera was asked for {int(t0 - last)} s ago", rules)
            return
        name = hub.blink_name_for(camera_id)
        if name is None or not hub.blink.caps.get("snapshot"):
            await self._fallback(event_id, camera_id, f"blink_{hub.blink.state}: snapshots need the hub's Blink sign-in", rules)
            return
        if any(s.camera_id == camera_id for s in hub.live.active()):
            await self._fallback(event_id, camera_id, "live_busy: a live view of this camera is open", rules)
            return
        recordings = getattr(hub, "recordings", None)
        if recordings is not None and recordings.expected(camera_id):
            # A display opens the live view within a second of the press, and Blink serves one thing at a time: the
            # snapshot must not take the camera from it. The picture is cut from that live view (live_record.py).
            await self._fallback(event_id, camera_id, "live_expected: a display opens the live view at a press", rules)
            return

        hub.snapshot_requests[camera_id] = t0
        self._update(event_id, state="requested", requested_at=time.time())
        self.counts["requested"] += 1
        future: asyncio.Future = asyncio.get_running_loop().create_future()
        self._inflight[camera_id] = future
        fetch = asyncio.get_running_loop().create_task(self._fetch(camera_id, name), name=f"doorbell-snapshot-{camera_id}")
        self.hub._side_tasks.add(fetch)  # the hub cancels it at stop
        fetch.add_done_callback(self.hub._side_tasks.discard)
        timeout = self.timeout_s()
        done, _ = await asyncio.wait({fetch}, timeout=timeout)
        if fetch in done:
            still_id, reason = self._outcome(fetch)
            self._settle(camera_id, future, still_id)
            if still_id:
                await self._offer(event_id, camera_id, still_id, "snapshot", arrived_s=time.monotonic() - t0, rules=rules)
            else:
                self.counts["refused"] += 1
                await self._fallback(event_id, camera_id, f"refused: {reason}", rules)
            return
        # Timed out: the camera may still answer. Its picture then becomes the camera's latest one, and the press's
        # picture too if no clip frame was sent meanwhile.
        self.counts["timeout"] += 1
        fetch.add_done_callback(lambda t: self._spawn(self._late(event_id, camera_id, t, future, t0), name="doorbell-late"))
        await self._fallback(event_id, camera_id, f"timeout: no picture from Blink within {timeout:g} s", rules)

    @staticmethod
    def _outcome(task: asyncio.Future) -> tuple[str | None, str]:
        try:
            return task.result(), ""
        except asyncio.CancelledError:
            return None, "cancelled"
        except BlinkUnavailable as exc:
            return None, f"{exc.reason}: {exc}"
        except Exception as exc:
            return None, type(exc).__name__

    def _settle(self, camera_id: str, future: asyncio.Future, still_id: str | None) -> None:
        if not future.done():
            future.set_result(still_id)
        if self._inflight.get(camera_id) is future:
            del self._inflight[camera_id]

    async def _late(self, event_id: str, camera_id: str, task: asyncio.Future, future: asyncio.Future, t0: float) -> None:
        still_id, reason = self._outcome(task)
        self._settle(camera_id, future, still_id)
        if not still_id:
            log.info("doorbell: the late snapshot for %s failed too (%s)", event_id, reason)
            return
        if await self._offer(event_id, camera_id, still_id, "snapshot", arrived_s=time.monotonic() - t0, late=True):
            self.counts["late_used"] += 1

    def _reusable(self, camera_id: str, gap: float) -> str | None:
        """Inside the gap: the last press picture, else a snapshot the button asked for, if it is that recent."""
        recent = self._recent.get(camera_id)
        if recent is not None and time.monotonic() - recent[0] < gap and self.hub.media.still(recent[1]) is not None:
            return recent[1]
        latest = self.hub.media.latest_still(camera_id)
        if latest is not None and latest.source == "snapshot" and time.time() - latest.taken_at < gap + 60:
            return latest.id
        return None

    async def _fetch(self, camera_id: str, blink_name: str) -> str:
        """Blink's snapshot, filed as the camera's latest still (no event yet). Returns the still's id."""
        return await self._store(camera_id, await self.hub.blink.snapshot(blink_name))

    async def _store(self, camera_id: str, jpeg: bytes) -> str:
        """A picture of the camera as it is now, filed as its latest still (no event yet). Returns the still's id."""
        hub = self.hub
        still = await asyncio.to_thread(hub.media.store_snapshot, camera_id, jpeg, hub.config.doc.system.timezone)
        now = time.time()
        with hub.db.transaction() as conn:
            conn.execute("INSERT OR IGNORE INTO cameras (id, created_at) VALUES (?, ?)", (camera_id, now))
            conn.execute(
                "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, score, rel_path, "
                "width, height, bytes, created_at) VALUES (?, ?, NULL, NULL, 'snapshot', 'best', NULL, ?, NULL, ?, ?, ?, ?, ?)",
                (still.id, camera_id, now, still.rel_path, still.width, still.height, still.bytes, now),
            )
            conn.execute("UPDATE cameras SET latest_still_id=?, latest_still_at=?, latest_source='snapshot' WHERE id=?", (still.id, now, camera_id))
        await asyncio.to_thread(hub.media.write_latest, camera_id, hub.settings.share_dir / still.rel_path)
        hub.bus.publish(messages.StillMsg(camera=camera_id, etag=still_etag(still.id)))
        return still.id

    async def _fallback(self, event_id: str, camera_id: str, reason: str, rules: asyncio.Task | None = None) -> None:
        pic = self._update(event_id, state="waiting_clip", reason=reason[:200])
        self.counts["fallback"] += 1
        if pic is None:
            return
        what = "a frame of the live view" if reason.startswith(("live_busy", "live_expected")) else "the clip's best frame"
        self._journal(event_id, camera_id, f"no snapshot ({reason}); {what} will be used", reason=reason[:200])
        if pic.get("clip_event"):  # the clip arrived first
            await self._use_clip(event_id, camera_id, pic["clip_event"], rules)

    async def _use_clip(self, event_id: str, camera_id: str, clip_event: str, rules: asyncio.Task | None = None) -> None:
        still = self.hub.media.event_still(clip_event)
        if still is None:
            self._journal(event_id, camera_id, "the clip that followed has no picture either", clip_event=clip_event)
            return
        # The press's own clip (its saved live view, live_record.py): the still is the press's already, no copy.
        await self._offer(event_id, camera_id, still.id, "clip", copy=clip_event != event_id, clip_event=clip_event, rules=rules)

    async def offer_live_frame(self, event_id: str, camera_id: str, jpeg: bytes) -> bool:
        """A frame of the live view that followed the press: its picture, unless it already has one. True if used."""
        press_ts = self.hub.db.scalar("SELECT ts FROM events WHERE id=?", (event_id,))
        if press_ts is None:
            return False
        still_id = await self._store(camera_id, jpeg)
        return await self._offer(event_id, camera_id, still_id, "live", arrived_s=max(0.0, time.time() - float(press_ts)))

    # ---- the picture --------------------------------------------------------------------------------

    async def _offer(
        self, event_id: str, camera_id: str, still_id: str, source: str, *, copy: bool = False, arrived_s: float | None = None,
        clip_event: str | None = None, late: bool = False, rules: asyncio.Task | None = None,
    ) -> bool:
        """Make ``still_id`` the press's picture and send the follow-up, unless the press already has one. True if used."""
        hub = self.hub
        if rules is not None:  # the press's own alert rows must exist before the follow-up is added to them
            await asyncio.wait({rules}, timeout=10)
        async with self._lock:
            pic = self.picture(event_id)
            if pic is None or pic.get("state") == "sent":
                return False
            src = hub.media.still(still_id)
            if src is None:
                return False
            press_still = still_id
            if copy:
                try:
                    data = await asyncio.to_thread(src.path.read_bytes)
                    made = await asyncio.to_thread(hub.media.store_snapshot, camera_id, data, hub.config.doc.system.timezone)
                except (OSError, MediaError) as exc:
                    log.warning("doorbell: could not copy the picture for %s: %s", event_id, exc)
                    return False
                clip_id = hub.db.scalar("SELECT clip_id FROM events WHERE id=?", (clip_event,)) if clip_event else None
                now = time.time()
                hub.db.execute(
                    "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, score, rel_path, "
                    "width, height, bytes, created_at) VALUES (?, ?, ?, ?, ?, 'best', NULL, ?, NULL, ?, ?, ?, ?, ?)",
                    (made.id, camera_id, event_id, clip_id, "clip" if source == "clip" else "snapshot", src.taken_at,
                     made.rel_path, made.width, made.height, made.bytes, now),
                )
                press_still = made.id
            else:
                hub.db.execute("UPDATE stills SET event_id=? WHERE id=?", (event_id, still_id))
            path = hub.settings.share_dir / hub.db.scalar("SELECT rel_path FROM stills WHERE id=?", (press_still,))
            if await asyncio.to_thread(hub.media.write_thumb, event_id, path):
                hub.db.execute("UPDATE events SET thumb=1 WHERE id=?", (event_id,))
            changes: dict[str, Any] = {"state": "sent", "source": source, "still": press_still, "sent_at": time.time()}
            if arrived_s is not None:
                changes["arrived_s"] = round(arrived_s, 1)
            if clip_event:
                changes["clip_event"] = clip_event
            if late:
                changes["late"] = True
            self._update(event_id, **changes)
        hub.db.execute("UPDATE alerts SET still_id=? WHERE event_id=? AND still_id IS NULL", (press_still, event_id))
        self._recent[camera_id] = (time.monotonic(), press_still)
        self.counts[f"sent_{source}"] += 1
        hub.bus.publish(messages.EventUpdatedMsg(event=event_id, change="stills"))
        how = {
            "snapshot": f"snapshot arrived {arrived_s:.1f} s after the press" if arrived_s is not None else "snapshot arrived",
            "clip": "used the best frame of the clip that followed",
            "reused": "reused the picture of the press just before",
            "live": f"used a frame of the live view, {arrived_s:.0f} s after the press" if arrived_s is not None else "used a frame of the live view",
        }[source]
        press_ts = hub.db.scalar("SELECT ts FROM events WHERE id=?", (event_id,)) or time.time()
        too_old = time.time() - float(press_ts) > hub.config.doc.system.alerts.max_age_s
        sent = 0 if too_old else self._follow_up(event_id)
        people = getattr(hub, "webpush", None)
        if people is not None and not too_old:
            try:  # the phones that showed the press get it again with the picture, replacing it (webpush.py)
                people.press_picture(event_id)
            except Exception:
                log.exception("doorbell: web push of the picture for %s failed", event_id)
        tail = " (too late to send it)" if too_old else (f"; sent to {sent} target{'s' if sent != 1 else ''}" if sent else "")
        self._journal(event_id, camera_id, f"{how}{' (after its timeout)' if late else ''}{tail}", source=source, still=press_still)
        return True

    def _follow_up(self, event_id: str) -> int:
        """One ``picture`` delivery per target that got (or is getting) the press's alert. Returns how many."""
        hub = self.hub
        now = time.time()
        added = 0
        for row in hub.db.all("SELECT id, deliveries FROM alerts WHERE event_id=? AND fired=1 ORDER BY id", (event_id,)):
            deliveries = loads(row["deliveries"], [])
            if any(d.get("kind") == PICTURE for d in deliveries):
                continue
            targets = [d["target"] for d in deliveries if d.get("kind") != PICTURE and d.get("state") in ("sent", "pending", "retry")]
            if not targets:
                continue
            deliveries += [{"target": t, "kind": PICTURE, "state": "pending", "attempts": 0, "error": None, "at": None} for t in targets]
            hub.db.execute("UPDATE alerts SET deliveries=?, next_retry_at=? WHERE id=?", (dumps(deliveries), now, row["id"]))
            hub.notifier.enqueue(int(row["id"]))
            added += len(targets)
        return added

    async def compose_picture(self, row) -> tuple[str, str, Any] | None:
        """(title, body, attachment) of a picture follow-up; None when the press has no picture (any more)."""
        hub = self.hub
        event_id = row["event_id"]
        still = hub.media.event_still(event_id)
        press = hub.events.get_row(event_id)
        if still is None or press is None:
            return None
        doc = hub.config.doc
        pic = loads(press["data"], {}).get("picture") or {}
        local = datetime.fromtimestamp(press["ts"], tz=tzrule.get_zone(doc.system.timezone)).strftime("%H:%M")
        how = {
            "snapshot": "a snapshot" + (f", {pic['arrived_s']:.0f} s after the press" if isinstance(pic.get("arrived_s"), (int, float)) else ""),
            "clip": "the best frame of the clip",
            "reused": "the picture of the press just before",
            "live": "from the live view" + (f", {pic['arrived_s']:.0f} s after the press" if isinstance(pic.get("arrived_s"), (int, float)) else ""),
        }.get(pic.get("source"), "a picture")
        body = f"Picture for the doorbell press at {local} ({how})."
        if doc.webapp.public_url:
            body += f"\n{doc.webapp.public_url}/events/{event_id}"
        try:
            attach = await asyncio.to_thread(hub.media.alert_image, still, [])
        except MediaError as exc:
            log.warning("doorbell: no picture to attach for %s: %s", event_id, exc)
            return None
        return clip_title(f"{row['title']} - picture"), body, attach

    # ---- the pipeline stage: the clip that follows a press --------------------------------------------------

    async def run(self, ctx: ClipContext) -> None:
        hub = self.hub
        window = float(self.cfg().clip_window_s)
        if hub.db.scalar("SELECT 1 FROM events WHERE id=? AND kind='doorbell' AND source='push'", (ctx.event_id,)):
            # The clip is the press's own: the saved live view that followed it (live_record.py).
            press_id = ctx.event_id
        else:
            press = hub.db.one(
                "SELECT id, ts, data FROM events WHERE kind='doorbell' AND source='push' AND camera_id=? AND ts >= ? AND ts <= ? "
                "ORDER BY ABS(ts - ?) LIMIT 1",
                (ctx.camera_id, ctx.start_utc - window, ctx.start_utc + CLIP_EARLY_S, ctx.start_utc),
            )
            if press is None:
                return
            press_id = press["id"]
            with hub.db.transaction() as conn:
                row = conn.execute("SELECT data FROM events WHERE id=?", (ctx.event_id,)).fetchone()
                if row is not None:
                    data = loads(row["data"], {})
                    data["press_event"] = press_id
                    conn.execute("UPDATE events SET data=? WHERE id=?", (dumps(data), ctx.event_id))
        pic = self.picture(press_id) or {}
        if not pic.get("clip_event"):
            pic = self._update(press_id, clip_event=ctx.event_id) or {}
        ctx.results[self.name] = {"press": press_id, "picture": pic.get("state")}
        state = pic.get("state")
        if state == "requested" and time.time() - float(pic.get("requested_at") or 0) > self.timeout_s() + STALE_REQUEST_S:
            # the hub restarted while it waited for the snapshot
            await self._fallback(press_id, ctx.camera_id, "the hub restarted while waiting for the snapshot")
        elif state == "waiting_clip" and pic.get("clip_event") == ctx.event_id:
            await self._use_clip(press_id, ctx.camera_id, ctx.event_id)
