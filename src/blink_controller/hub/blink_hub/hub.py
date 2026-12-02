"""The hub's parts, wired together, with one start and one stop.

The two HTTP surfaces (api_device.py, api_web.py) are built around one ``Hub`` and share it.
"""

from __future__ import annotations

import asyncio
import logging
import os
import time
from typing import Any

from . import ffmpeg, messages, mounts, sm2
from .alerts import AlertService
from .audit import AuditLog
from .blink import BlinkClient, BlinkUnavailable, NotConfiguredBlink
from .config import ConfigSnapshot, ConfigStore, Rejection, SecretsStore
from .db import Database
from .detect_worker import Detector, WorkerDetector
from .detection import DetectionStage
from .devices import DeviceRegistry
from .doorbell_shot import DoorbellShots
from .events import EventBus, EventStore
from .health import HealthService
from .health import ensure_schema as health_schema
from .ingest import IngestService
from .live import LiveManager
from .live_record import LiveRecordings
from .media import MediaService, still_etag
from .models import YOLOX_S
from .notify import Notifier
from .pipeline import Pipeline, StillsStage
from .push import PushService
from .retention import RetentionService
from .settings import Settings
from .webpush import WebPush

log = logging.getLogger(__name__)


class Hub:
    def __init__(
        self, settings: Settings, blink: BlinkClient | None = None, detector: Detector | None = None,
        notify_options: dict[str, Any] | None = None, push_command: list[str] | None = None,
        webpush_options: dict[str, Any] | None = None,
    ) -> None:
        self.settings = settings
        self.db = Database(settings.db_path)
        self.bus = EventBus()
        self.secrets = SecretsStore(settings.secrets_path)
        self.config = ConfigStore(
            settings.config_dir, default_timezone=settings.default_timezone, history_keep=settings.config_history_keep
        )
        self.events = EventStore(self.db, self.bus)
        self.audit = AuditLog(self.db, zone=lambda: self.config.doc.system.timezone)
        self.media = MediaService(settings, self.db)
        if blink is None and settings.blink_enabled:
            from .blink_cloud import CloudBlink

            # The guard asks push_allowed() at every request: the two push paths open only while both switches are on.
            blink = CloudBlink(settings.data_dir / "blink", poll_s=settings.blink_poll_s, push_gate=self.push_allowed)
        self.blink: BlinkClient = blink or NotConfiguredBlink()
        self.blink.bind(self._blink_state_changed, self._blink_cameras)
        self._blink_last_state: str = self.blink.state

        # The post-ingest pipeline. The order of this list is the order the stages run in.
        self.detector: Detector = detector or WorkerDetector(settings.models_dir / YOLOX_S.name, timeout_s=settings.detect_timeout_s)
        self.detection = DetectionStage(settings, self.db, self.config, self.media, self.events, self.detector)
        self.alerts = AlertService(self.db, self.config, self.media, self.events, self.camera_armed)
        # notify_options (send=, retry_delays=, poll_s=) let tests stand in for Apprise and shorten the retry clock.
        self.notifier = Notifier(self.db, self.secrets, lambda: self.config.doc, self.alerts.compose, settings.apprise_dir, **(notify_options or {}))
        self.alerts.notifier = self.notifier
        # A doorbell press with a picture (plan 5.1): the snapshot at a press, and the last pipeline stage (a press's clip).
        self.doorbell = DoorbellShots(self)
        self.notifier.compose_picture = self.doorbell.compose_picture
        # Web Push to people's phones (kents_plan_v02 section 1): the notifier's built-in kind beside Apprise.
        self.webpush = WebPush(self.db, self.secrets, lambda: self.config.doc, self.media, self.alerts, **(webpush_options or {}))
        self.notifier.people = self.webpush
        self.webpush.http_hosts.update(h.strip().lower() for h in settings.webpush_test_hosts.split(",") if h.strip())
        self.pipeline = Pipeline(
            settings,
            self.db,
            self.bus,
            stages=[StillsStage(settings, self.db, self.config, self.media), self.detection, self.alerts, self.doorbell],
        )
        self.ingest = IngestService(settings, self.db, self.config, self.events, on_filed=self.pipeline.enqueue)
        self.devices = DeviceRegistry(settings, self.db, self.secrets, self.config, self.events, self.bus)
        self.retention = RetentionService(settings, self.db, self.config, self.events, self.bus, self.media, self.ingest)
        self.live = LiveManager(self)
        # Blink push (spike H4): idle unless both switches are on (system.push_events and BLINK_HUB_PUSH=1).
        self.push = PushService(settings, self.config, self.events, self.bus, self.alerts, self.blink, command=push_command)
        # The health watch (plan 5.2): checks every minute, an alert per change of level.
        self.health = HealthService(self)
        # The live view that follows a press, saved as the press's video (live_record.py).
        self.recordings = LiveRecordings(self)
        self.push.on_press = self._on_press
        self.push.on_drive = self.health.drive_changed

        # Per-camera status from Blink (online, battery), filled by a Blink implementation.
        self.camera_status: dict[str, dict[str, Any]] = {}
        self.snapshot_requests: dict[str, float] = {}  # camera id -> time of the last on-request snapshot
        self.tools: dict[str, str | None] = {}
        self.started_at: float | None = None
        self._tasks: list[asyncio.Task] = []
        self._side_tasks: set[asyncio.Task] = set()
        self._started = False

    # ---- lifecycle ----------------------------------------------------------------------------------

    def storage(self) -> dict[str, mounts.Where]:
        """Where the share and the private folder really are (System page; the start-up check)."""
        return {"share": mounts.where(self.settings.share_dir), "data": mounts.where(self.settings.data_dir)}

    async def start(self) -> None:
        s = self.settings
        places = self.storage()
        for label, place in places.items():
            log.info("storage: %s", place.describe())
        if s.require_mounts:
            bad = [p for p in places.values() if not p.own_mount]
            if bad:
                raise RuntimeError(
                    "refusing to start: " + "; ".join(p.describe() for p in bad) + ". Anything written there would be "
                    "lost when the container is recreated. Map these folders to folders on the server (Unraid: the "
                    "container's path settings; Compose: volumes), or set BLINK_HUB_REQUIRE_MOUNTS=false to allow it."
                )
        for folder in (s.share_dir, s.config_dir, s.clips_dir, s.stills_dir, s.thumbs_dir, s.incoming_dir,
                       s.data_dir, s.cache_dir, s.firmware_dir):
            folder.mkdir(parents=True, exist_ok=True)
        for folder, label in ((s.share_dir, "share"), (s.data_dir, "data")):
            if not os.access(folder, os.W_OK):
                raise RuntimeError(f"the {label} folder {folder} is not writable by this user")

        self.db.open()
        health_schema(self.db)
        self.audit.open()
        self.secrets.load()
        self.webpush.open()
        self.bus.bind(asyncio.get_running_loop())
        self.config.on_change.append(self._config_changed)
        self.config.on_reject.append(self._config_rejected)
        self.config.load()
        self.devices.bootstrap()
        self.ingest.recover()
        requeued = self.pipeline.enqueue_unfinished()
        self.notifier.recover()

        self.tools = {
            "ffmpeg": await asyncio.to_thread(ffmpeg.version, s.ffmpeg),
            "ffprobe": await asyncio.to_thread(ffmpeg.version, s.ffprobe),
        }
        for name, found in self.tools.items():
            if found is None:
                log.error("%s was not found (%s): clips cannot be checked or turned into stills", name, getattr(s, name))

        await self.blink.start()
        self._tasks = [
            asyncio.create_task(self.pipeline.run_forever(), name="pipeline"),
            asyncio.create_task(self.notifier.run_forever(), name="notifier"),
            asyncio.create_task(self._watch_config(), name="config-watch"),
            asyncio.create_task(self.retention.run_forever(), name="retention"),
            asyncio.create_task(self.devices.watch(), name="device-watch"),
            asyncio.create_task(self.push.run_forever(), name="push"),
            asyncio.create_task(self.health.run_forever(), name="health"),
        ]
        self.recordings.recover()
        self.started_at = time.time()
        self._started = True
        if s.break_glass_token:
            log.warning("BREAK-GLASS ADMIN IS ENABLED (BLINK_HUB_BREAK_GLASS_TOKEN is set). Unset it after first setup.")
        log.info(
            "hub started: share=%s data=%s config v%d (%s), %d display key(s), %d clip(s) queued for stills",
            s.share_dir, s.data_dir, self.config.snapshot.version, self.config.etag, len(self.secrets.device_ids()), requeued,
        )

    async def stop(self) -> None:
        if not self._started:
            return
        self._started = False
        await self.live.stop()  # before Blink: each session tells Blink it is done (B22)
        for task in [*self._tasks, *self._side_tasks]:
            task.cancel()
        await asyncio.gather(*self._tasks, *self._side_tasks, return_exceptions=True)
        self._tasks = []
        self._side_tasks.clear()
        await self.ingest.stop()
        await self.push.stop()
        await self.detector.close()
        await self.blink.stop()
        self.db.close()
        log.info("hub stopped")

    # ---- configuration events -----------------------------------------------------------------------

    async def _watch_config(self) -> None:
        while True:
            await asyncio.sleep(self.settings.config_poll_s)
            try:
                self.config.check_disk()
            except Exception:
                log.exception("config: checking the file failed")

    def _on_press(self, event_id: str, camera_id: str, ts: float, rules: asyncio.Task | None = None) -> None:
        """A doorbell press heard through Blink push, after its text alert was started (push.py)."""
        try:
            self.recordings.on_press(event_id, camera_id)  # a live view already open is recorded from now
        except Exception:
            log.exception("live: could not start recording for the press %s", event_id)
        self.doorbell.on_press(event_id, camera_id, ts, rules)

    def push_allowed(self) -> bool:
        """Both push switches (spike H4). Closed until the push service exists."""
        push = getattr(self, "push", None)
        return push.enabled() if push is not None else False

    def _config_changed(self, snap: ConfigSnapshot, actor: str) -> None:
        self.push.wake()
        self.events.record_system(
            "config_saved", f"Configuration version {snap.version} saved by {actor}",
            data={"version": snap.version, "etag": snap.etag, "actor": actor},
        )
        self.bus.publish(messages.ConfigChangedMsg(etag=snap.etag))

    def _config_rejected(self, rejection: Rejection) -> None:
        lines = [f"{e['loc']}: {e['msg']}" for e in rejection.errors]
        self.events.record_system(
            "config_rejected",
            "config.json was edited by hand and is not valid; the last good version stays in force",
            data={"source": rejection.source, "errors": lines},
        )
        self.bus.publish(messages.ConfigRejectedMsg(errors=lines))

    # ---- Blink ----------------------------------------------------------------------------------

    def _blink_state_changed(self, state: str) -> None:
        before, self._blink_last_state = self._blink_last_state, state
        self.bus.publish(messages.BlinkMsg(state=state))
        if state == "ok" and before != "ok":
            self.events.record_system("blink_ok", "The hub is signed in to Blink")
        elif state == "needs_login" and before == "ok":
            self.events.record_system("blink_needs_login", "Blink needs a new sign-in (System page)")
        elif state == "unreachable" and before == "ok":
            self.events.record_system("blink_unreachable", "Blink cannot be reached; the hub keeps trying")
        if state != "ok":
            self.camera_status.clear()

    def _blink_cameras(self, cams: list[Any]) -> None:
        """A new home-screen read: link and add cameras, then each camera's online and battery state."""
        for note in self.config.sync_blink_cameras(cams):
            self.events.record_system("blink_camera", note)
        by_id = {c.key: c for c in cams}
        by_name = {sm2.match_key(c.name): c for c in cams}
        status: dict[str, dict[str, Any]] = {}
        for cam in self.config.doc.system.cameras:
            found = by_id.get(cam.blink_id) or by_name.get(sm2.match_key(cam.blink_name or cam.name))
            if found is not None:
                status[cam.id] = {"online": found.online, "battery": found.battery, "armed": found.armed}
        if status != self.camera_status:
            self.camera_status = status
            # Displays and pages refetch the camera list on this message.
            self.bus.publish(messages.BlinkMsg(state=self.blink.state))

    def camera_armed(self, camera_id: str) -> bool | None:
        """Blink's armed state for the camera's system from the last status read; None = unknown (a rule then passes)."""
        return self.camera_status.get(camera_id, {}).get("armed")

    def blink_name_for(self, camera_id: str) -> str | None:
        cam = self.config.doc.camera(camera_id)
        if cam is None:
            return None
        return cam.blink_id or cam.blink_name or cam.name

    def start_snapshot(self, camera_id: str) -> None:
        task = asyncio.create_task(self._snapshot(camera_id), name=f"snapshot-{camera_id}")
        self._side_tasks.add(task)
        task.add_done_callback(self._side_tasks.discard)

    async def _snapshot(self, camera_id: str) -> None:
        """On-request snapshot (5.4): ask Blink, file the picture as the camera's latest still."""
        cam = self.config.doc.camera(camera_id)
        name = self.blink_name_for(camera_id)
        if cam is None or name is None:
            return
        try:
            jpeg = await self.blink.snapshot(name)
            still = await asyncio.to_thread(self.media.store_snapshot, camera_id, jpeg, self.config.doc.system.timezone)
        except BlinkUnavailable as exc:
            self.events.record_system("snapshot_failed", f"Snapshot from {cam.name} failed: {exc}", data={"camera": camera_id, "reason": exc.reason})
            return
        except Exception as exc:  # a picture Pillow cannot read, a full disk
            log.exception("snapshot from %s could not be stored", camera_id)
            self.events.record_system("snapshot_failed", f"Snapshot from {cam.name} could not be stored: {type(exc).__name__}", data={"camera": camera_id})
            return
        now = time.time()
        with self.db.transaction() as conn:
            conn.execute("INSERT OR IGNORE INTO cameras (id, created_at) VALUES (?, ?)", (camera_id, now))
            conn.execute(
                "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, score, rel_path, "
                "width, height, bytes, created_at) VALUES (?, ?, NULL, NULL, 'snapshot', 'best', NULL, ?, NULL, ?, ?, ?, ?, ?)",
                (still.id, camera_id, now, still.rel_path, still.width, still.height, still.bytes, now),
            )
            conn.execute(
                "UPDATE cameras SET latest_still_id=?, latest_still_at=?, latest_source='snapshot' WHERE id=?",
                (still.id, now, camera_id),
            )
        await asyncio.to_thread(self.media.write_latest, camera_id, self.settings.share_dir / still.rel_path)
        self.bus.publish(messages.StillMsg(camera=camera_id, etag=still_etag(still.id)))

    # ---- shared figures -----------------------------------------------------------------------------

    def trusted_proxies_extra(self) -> list[str]:
        return self.settings.parsed_trusted_proxies()
