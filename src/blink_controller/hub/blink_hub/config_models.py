"""The shared configuration document: these models are the schema (technical approach 5.12).

``config.json`` on the share has three trees, ``system``, ``esp_devices`` and ``webapp``
(FR-CFG-01). Every model forbids unknown keys, so a typo in a hand edit is refused instead of
silently ignored (FR-CFG-02). ``contract/config.schema.json`` is generated from this file.

Secrets never appear here (FR-CFG-05): an alert target names a secret, and the value lives in the
private data folder.
"""

from __future__ import annotations

import ipaddress
import re
from typing import Annotated, Literal
from urllib.parse import urlsplit

from pydantic import BaseModel, ConfigDict, Field, field_validator, model_validator

from . import tzrule

ID_PATTERN = r"^[a-z0-9][a-z0-9_-]{0,63}$"
DEVICE_ID_PATTERN = r"^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$"
WINDOW_PATTERN = r"^([01]\d|2[0-3]):[0-5]\d-([01]\d|2[0-3]):[0-5]\d$"
WINDOW_OR_EMPTY_PATTERN = r"^(([01]\d|2[0-3]):[0-5]\d-([01]\d|2[0-3]):[0-5]\d)?$"
CLOCK_PATTERN = r"^([01]\d|2[0-3]):[0-5]\d$"
TALK_GAIN_MAX_DB = 24  # talk.py clamps a per-unmute value to the same range

Ident = Annotated[str, Field(pattern=ID_PATTERN)]
DeviceId = Annotated[str, Field(pattern=DEVICE_ID_PATTERN)]
Fraction = Annotated[float, Field(ge=0.0, le=1.0)]
Weekday = Literal["mon", "tue", "wed", "thu", "fri", "sat", "sun"]
Role = Literal["admin", "family", "viewer"]  # ordered model, lowest first, in auth.ROLES


class Model(BaseModel):
    model_config = ConfigDict(extra="forbid")


# ---- system ---------------------------------------------------------------------------------


class HighlightCfg(Model):
    """One kind of tile highlight on a camera: shown or not, and for how long."""

    on: bool = Field(default=True, description="Draw this highlight.")
    s: int = Field(default=30, ge=5, le=300, description="Seconds the highlight stays unless the tile is tapped.")


class CameraHighlightsCfg(Model):
    """What a camera's tile shows when something happens, on the displays and on the web dashboard.

    Priority on a tile: doorbell > motion > clip. A weaker one never replaces a stronger one that is still on.
    """

    doorbell: HighlightCfg = Field(
        default=HighlightCfg(),
        description="A doorbell press heard through Blink push: green border and the bell. Doorbell cameras only.",
    )
    motion: HighlightCfg = Field(
        default=HighlightCfg(),
        description="Immediate movement heard through Blink push: a quiet green border and a 'Movement' note. No banner, chime or wake.",
    )
    clip: HighlightCfg = Field(
        default=HighlightCfg(),
        description="A fresh clip arrived from the Sync Module's queue (ended within the last 3 minutes): a quiet light yellow border.",
    )


class CameraCfg(Model):
    id: Ident = Field(description="Stable id; also the camera's folder name on the share.")
    name: str = Field(min_length=1, max_length=64, description="Name shown on screens.")
    blink_name: str = Field(
        default="", max_length=64,
        description="The camera's name in Blink. Clips are matched to a camera by this name, "
        "ignoring case, spaces and punctuation.",
    )
    type: Literal["camera", "doorbell"] = "camera"
    order: int = Field(default=0, ge=0, description="Position on the summary; lowest first.")
    visible: bool = True
    blink_id: str = Field(
        default="", max_length=64, pattern=r"^([0-9]{1,20}_(camera|doorbell|owl)_[0-9]{1,20})?$",
        description="Blink's own id for this camera, set by the hub when it reads Blink's camera list. "
        "It keeps the link when the camera is renamed in the Blink app. Empty = not linked yet.",
    )
    highlights: CameraHighlightsCfg = Field(
        default=CameraHighlightsCfg(),
        description="Tile highlights for this camera: doorbell press, immediate movement and a fresh clip, each on or off with its own seconds.",
    )
    talk_gain_db: int | None = Field(
        default=None, ge=0, le=TALK_GAIN_MAX_DB,
        description="Talk loudness for this camera: how many dB the hub boosts the browser's microphone before it goes to the "
        "camera's speaker (compressed and limited, so it does not clip). Empty = system.live.talk_gain_db. "
        "Only cameras that can talk use it.",
    )


class SnapshotsCfg(Model):
    default_interval_min: int = Field(default=0, ge=0, description="Scheduled snapshots; 0 = off.")
    min_interval_min: int = Field(default=15, ge=1, description="Floor for any scheduled interval.")
    on_request_min_gap_s: int = Field(default=60, ge=10, description="One on-request snapshot per camera per this many seconds.")


class LiveCfg(Model):
    cap_s: int = Field(default=300, ge=30)
    rest_s: int = Field(default=60, ge=0)
    opens_per_hour: int = Field(default=40, ge=1)
    linger_s: int = Field(default=8, ge=0)
    doorbell_s: int = Field(
        default=60, ge=15, le=300,
        description="A live view opened BY a doorbell press (a display with device.live.auto_open_doorbell, or a browser "
        "with 'Open live view when the doorbell is pressed') closes by itself after this many seconds of picture, unless "
        "someone touches it; then it runs to cap_s like any other. The hub never starts a live view on a press itself.",
    )
    talk_gain_db: int = Field(
        default=12, ge=0, le=TALK_GAIN_MAX_DB,
        description="Talk loudness for every camera without its own (Settings, Cameras): dB the hub boosts the browser's "
        "microphone by before it goes to the camera's speaker, with a compressor and a limiter so it does not clip. "
        "0 = as the browser sends it. Takes effect at the next unmute.",
    )


class StillsCfg(Model):
    max: int = Field(default=4, ge=1, le=8, description="Stills kept per clip.")
    method: Literal["iframe_ssim"] = "iframe_ssim"
    target_width: int = Field(default=1280, ge=160, le=3840, description="Stills wider than this are scaled down.")


class BackgroundCfg(Model):
    seed: Literal["reference_still", "first_frame"] = "reference_still"
    alpha: Fraction = 0.01
    calibration_alpha: Fraction = 0.2


class LightingCfg(Model):
    skip_fraction: Fraction = 0.8
    skip_frames_after: int = Field(default=5, ge=0)


class ObjectsCfg(Model):
    """What moved: person, vehicle or animal, from a local detector (N1 design 1.2)."""

    enabled: bool = True
    min_score: Fraction = Field(default=0.5, description="A frame counts towards a label from this score.")
    strong_score: Fraction = Field(default=0.8, description="One frame at this score is enough to count a label.")
    min_frames: int = Field(default=2, ge=1, le=24, description="Frames at min_score a label needs when none reaches strong_score.")
    max_frames: int = Field(default=24, ge=6, le=48, description="Most frames looked at in one clip (at least 6 are looked at).")
    budget_s: float = Field(default=20, ge=2, le=120, description="Wall time for one clip; what was seen by then stands and analysis.partial is set.")
    ignore_static: bool = Field(default=True, description="Objects that do not move (a parked car) do not count.")


class DetectionCfg(Model):
    frame_height: int = Field(default=180, ge=60, le=1080)
    sample_fps: float = Field(default=5, gt=0, le=30)
    improve_contrast: bool = True
    background: BackgroundCfg = BackgroundCfg()
    lighting: LightingCfg = LightingCfg()
    max_area_fraction: Fraction = 0.9
    min_event_frames: int = Field(default=2, ge=1)
    merge_gap_s: float = Field(default=2.0, ge=0)
    stills: StillsCfg = StillsCfg()
    objects: ObjectsCfg = ObjectsCfg()


class DrawnOn(Model):
    still_id: str | None = None
    width: int = Field(gt=0)
    height: int = Field(gt=0)


class SensitivityCfg(Model):
    pixel_threshold: int = Field(default=30, ge=1, le=255)
    min_changed_fraction: Fraction = 0.004
    enter_frames: int = Field(default=3, ge=1)
    exit_frames: int = Field(default=3, ge=1)


class ZoneCfg(Model):
    id: Ident
    camera_id: Ident
    name: str = Field(min_length=1, max_length=64)
    enabled: bool = True
    kind: Literal["include", "ignore"] = "include"
    polygon: list[tuple[Fraction, Fraction]] = Field(
        min_length=3, description="Corner points as fractions of the picture (0-1), so a zone survives a change of picture size."
    )
    drawn_on: DrawnOn | None = None
    sensitivity: SensitivityCfg = SensitivityCfg()
    color: str = Field(default="#ff9900", pattern=r"^#[0-9a-fA-F]{6}$")


class ScheduleWindow(Model):
    days: list[Weekday] = ["mon", "tue", "wed", "thu", "fri", "sat", "sun"]
    start: str = Field(default="00:00", pattern=CLOCK_PATTERN)
    end: str = Field(default="00:00", pattern=CLOCK_PATTERN, description="Equal to start = the whole day; earlier than start = past midnight.")


class ScheduleCfg(Model):
    windows: list[ScheduleWindow] = Field(default=[], description="Empty = always.")


class CooldownCfg(Model):
    per_camera: int = Field(default=120, ge=0)
    global_: int = Field(default=0, ge=0, alias="global")

    model_config = ConfigDict(extra="forbid", populate_by_name=True)


TEMPLATE_NAMES = (
    "what", "label", "camera", "camera_id", "zones", "time", "date", "event_id", "base_url", "rule",
)
_TEMPLATE_TOKEN = re.compile(r"\{([^{}]*)\}")
Label = Literal["person", "vehicle", "animal"]


def _check_template(value: str) -> str:
    for name in _TEMPLATE_TOKEN.findall(value):
        if name not in TEMPLATE_NAMES:
            raise ValueError(f"unknown name {{{name}}}; the names are " + ", ".join("{" + n + "}" for n in TEMPLATE_NAMES))
    return value


class AlertRuleCfg(Model):
    id: Ident
    name: str = Field(default="", max_length=64, description="Shown in lists and as {rule}; empty = the id.")
    enabled: bool = True
    cameras: list[Ident] = Field(default=[], description="Empty = every camera.")
    labels: list[Label] = Field(
        default=[], description="What must have been seen. Empty = any movement. Needs the detector: without it a rule with labels never fires."
    )
    kinds: list[Literal["motion", "doorbell"]] = Field(
        default=["motion", "doorbell"],
        description="Kinds of event. A doorbell camera's clip is 'motion'; 'doorbell' is for a press (push, later).",
    )
    required_zones: list[Ident] = Field(default=[], description="Empty = the whole picture.")
    severity: Literal["alert", "detection"] = "alert"
    schedule: ScheduleCfg = ScheduleCfg()
    armed: Literal["any", "armed", "disarmed"] = "any"
    cooldown_s: CooldownCfg = CooldownCfg()
    notify_on: list[Literal["new", "severity_upgrade"]] = ["new", "severity_upgrade"]
    in_app: bool = Field(default=True, description="Show on the displays and in the web app.")
    external: bool = Field(default=True, description="Send to the alert targets.")
    targets: list[str] = Field(default=[], description="Names from alert_targets. Empty = all of them.")
    attach: Literal["best_still", "none"] = "best_still"
    title: str = Field(
        default="{what} at {camera}", max_length=200,
        description="Names: " + " ".join("{" + n + "}" for n in TEMPLATE_NAMES) + ". The hub cuts the result at 96 characters.",
    )
    body: str = Field(default="{what} at {camera} at {time} on {date}", max_length=500, description="Text of an external message; the link follows on its own line.")
    link: str = "{base_url}/events/{event_id}"
    snooze_until: str | None = Field(default=None, description="ISO 8601 time; alerts from this rule are held until then.")

    @field_validator("title", "body", "link")
    @classmethod
    def _known_names(cls, v: str) -> str:
        return _check_template(v)


class AlertTargetCfg(Model):
    name: str = Field(min_length=1, max_length=32, pattern=r"^[A-Za-z0-9_-]+$")
    secret: str = Field(
        min_length=1, max_length=64, pattern=r"^[A-Za-z0-9_.-]+$",
        description="Name of the entry in the hub's private secrets file that holds the service address.",
    )
    enabled: bool = True


class RetentionCfg(Model):
    alert_days: int = Field(default=30, ge=1, description="Days to keep clips whose event is an alert.")
    detection_days: int = Field(default=10, ge=1, description="Days to keep every other clip.")
    share_cap_gb: float = Field(default=200, gt=0, description="Size cap for clips and stills on the share.")


class CardCfg(Model):
    keep_days: int = Field(default=30, ge=1)
    min_free_pct: int = Field(default=20, ge=1, le=90)
    warn_free_gb: float = Field(default=4, ge=0.5)
    cleanup_window: str = Field(default="03:00-04:00", pattern=WINDOW_PATTERN)
    archive_backup_folder: bool = Field(default=False, description="Also accept clips from blink_backup/ (FR-CLIP-14).")
    clip_name_times: Literal["utc", "local"] = Field(
        default="utc",
        description="Clock of the times in blink/ file names: 'utc', or 'local' (system.timezone). Prior art says UTC; not yet measured on this module.",
    )
    backup_name_times: Literal["utc", "local"] = Field(
        default="local",
        description="Clock of the times in blink_backup/ file names. Measured 2026-11-21: local time.",
    )


class AlertsCfg(Model):
    max_age_s: int = Field(default=600, ge=30, description="An event older than this is not announced (a backlog after an outage).")
    max_per_hour: int = Field(default=20, ge=1, description="Cap on external sends an hour; above it they are held and one notice is sent.")


class ExportCfg(Model):
    max_gb: float = Field(default=50, gt=0, le=4000, description="The most one export (Timeline, Export) may hold, in GB.")


class DoorbellCfg(Model):
    """A doorbell press with a picture (plan 5.1, doorbell_shot.py)."""

    snapshot: bool = Field(
        default=True,
        description="At a press heard through Blink push, ask the doorbell for a snapshot (one Blink thumbnail command, "
        "never more often than system.snapshots.on_request_min_gap_s) and send it as a follow-up to the press alert. The "
        "text alert never waits for it. When Blink refuses or does not answer in time, the best frame of the clip that "
        "follows the press is sent instead. Each snapshot wakes the camera and uses its battery.",
    )
    snapshot_timeout_s: int = Field(
        default=40, ge=10, le=120,
        description="How long the press waits for Blink's snapshot before it falls back to the clip's frame. A snapshot that "
        "arrives later still becomes the camera's latest picture.",
    )
    clip_window_s: int = Field(
        default=120, ge=30, le=300,
        description="A clip at the doorbell that starts within this many seconds after a press belongs to it: it is linked to "
        "the press, and its best frame is the press's picture when the snapshot failed. A live view of the doorbell that "
        "opens within the same time after a press is the one record_live saves.",
    )
    record_live: bool = Field(
        default=True,
        description="Save the live view that follows a press as the press's video. Blink records no clip of a press while "
        "a live view of the doorbell is open (a display or page that opens it at a press), so without this such a press has "
        "no video. The hub keeps what it relays, without re-encoding; it never starts a live view for this. While a display "
        "set to open the live view at a press is online, the press's picture is a frame of that live view and no snapshot "
        "is asked for.",
    )


class HealthSwitchCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")


class HealthDisplayCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")
    minutes: int = Field(default=10, ge=1, le=1440, description="A display not heard from for this long is a problem.")


class HealthMinutesCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")
    minutes: int = Field(default=15, ge=1, le=1440, description="How long the state may be wrong before it is a problem.")


class HealthNoClipsCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")
    hours: int = Field(default=6, ge=1, le=72, description="A camera with movement pushes but no clip filed in this many hours is a problem.")
    min_motion: int = Field(default=3, ge=1, le=1000, description="Movement pushes the camera must have sent in that time before the check speaks.")


class HealthShareCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")
    min_free_pct: int = Field(default=10, ge=1, le=90, description="Less free space than this on the share is a problem.")


class HealthCardCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")
    min_free_gb: float = Field(
        default=2, ge=0.1, le=1000,
        description="Less free space than this on a display's card is a problem. Only when the display reports its free space.",
    )


class HealthWifiCfg(Model):
    on: bool = Field(default=True, description="Watch this and alert when it changes.")
    max_drops: int = Field(default=10, ge=1, le=1000, description="More Wi-Fi drops than this in 24 hours on a display is a problem.")


class HealthCfg(Model):
    """The health watch (plan 5.2, health.py): checked every minute; a change of level is one alert, and one more when it clears."""

    enabled: bool = Field(default=True, description="Alert on health changes. Off = the System page still shows them, nothing is sent.")
    external: bool = Field(default=True, description="Also send health alerts to the alert targets (not only to the web app).")
    targets: list[str] = Field(default=[], description="Names from alert_targets for health alerts. Empty = all of them.")
    display_offline: HealthDisplayCfg = HealthDisplayCfg()
    drive_removed: HealthSwitchCfg = Field(
        default=HealthSwitchCfg(), description="Blink reports the Sync Module's USB drive removed (a push); clears when Blink reports it inserted or a display sees the module write again.",
    )
    no_clips: HealthNoClipsCfg = HealthNoClipsCfg()
    blink_signin: HealthMinutesCfg = Field(default=HealthMinutesCfg(), description="The hub's Blink sign-in is not ok.")
    push: HealthMinutesCfg = Field(default=HealthMinutesCfg(), description="Blink push is switched on but not connected.")
    battery: HealthSwitchCfg = Field(default=HealthSwitchCfg(), description="A camera reports a low battery.")
    share_space: HealthShareCfg = HealthShareCfg()
    card_space: HealthCardCfg = HealthCardCfg()
    detector: HealthSwitchCfg = Field(default=HealthSwitchCfg(), description="The object detector cannot run (model missing or damaged).")
    wifi: HealthWifiCfg = HealthWifiCfg()


class PersonCfg(Model):
    """One person who signs in through the proxy (kents_plan_v02 2.2): a readable way to give a role.

    Feeds the same role resolution as ``webapp.users``; the higher role wins when both name someone.
    """

    id: Ident = Field(description="Short id, e.g. 'parent1'. Shown nowhere but the configuration.")
    name: str = Field(min_length=1, max_length=40, description="Display name, shown in the header and wherever the app says who did something.")
    logins: list[Annotated[str, Field(min_length=1, max_length=200)]] = Field(
        min_length=1, max_length=8,
        description="The sign-in names the proxy sends for this person (Remote-User or Remote-Email), matched without regard to case.",
    )
    role: Role = Field(default="viewer", description="viewer, family or admin (kents_plan_v02 2.2).")

    @field_validator("name")
    @classmethod
    def _name_trimmed(cls, v: str) -> str:
        v = v.strip()
        if not v or any(ord(ch) < 32 for ch in v):
            raise ValueError("a display name needs visible characters and no control characters")
        return v

    @field_validator("logins")
    @classmethod
    def _logins_trimmed(cls, v: list[str]) -> list[str]:
        out = []
        for item in v:
            item = item.strip()
            if not item or any(ch.isspace() or ord(ch) < 32 for ch in item):
                raise ValueError(f"sign-in name {item!r} must not be empty or hold spaces")
            out.append(item)
        return out


class WebPushTtlCfg(Model):
    doorbell: int = Field(default=60, ge=0, le=86400, description="Seconds a doorbell press waits for a phone that is off (urgency high).")
    alert: int = Field(default=600, ge=0, le=86400, description="Seconds a movement alert waits (urgency normal).")
    health: int = Field(default=3600, ge=0, le=86400, description="Seconds a health alert waits (urgency low).")


class WebPushCfg(Model):
    """Notifications to the family's phones by Web Push (kents_plan_v02 section 1). The keys are made on first use and kept
    in the private secrets file; only the encrypted message leaves the house, through the browser maker's push service."""

    enabled: bool = Field(default=True, description="Send Web Push notifications to the devices people switched on.")
    contact: str = Field(
        default="https://blink-hub.invalid",
        pattern=r"^(mailto:[^@\s]+@[^@\s]+|https://[A-Za-z0-9.-]+)$",
        description="Who runs this hub, for the push services (the VAPID 'sub' claim): a mailto: address or an https:// site with "
        "no path. Set it to your own; the default is a placeholder.",
    )
    ttl_s: WebPushTtlCfg = WebPushTtlCfg()
    pictures: bool = Field(
        default=True,
        description="Put the event's thumbnail in the notification through a signed link that works for 10 minutes and for that "
        "one picture only.",
    )
    max_per_user_hour: int = Field(default=30, ge=1, le=1000, description="Flood guard: at most this many notifications per person per hour.")


class SystemCfg(Model):
    timezone: str = Field(default="Australia/Brisbane", description="IANA zone name used for clip folders, schedules and the displays' clocks.")
    share_network_path: str = Field(default="", max_length=260, description="The share's network path, shown beside clips so a file can be found from a PC. Display only.")
    cameras: list[CameraCfg] = []
    snapshots: SnapshotsCfg = SnapshotsCfg()
    live: LiveCfg = LiveCfg()
    detection: DetectionCfg = DetectionCfg()
    zones: list[ZoneCfg] = []
    alert_rules: list[AlertRuleCfg] = []
    alert_targets: list[AlertTargetCfg] = []
    alerts: AlertsCfg = AlertsCfg()
    retention: RetentionCfg = RetentionCfg()
    card: CardCfg = CardCfg()
    export: ExportCfg = ExportCfg()
    doorbell: DoorbellCfg = DoorbellCfg()
    health: HealthCfg = HealthCfg()
    push_events: bool = Field(default=False, description="Receive Blink push notifications. Opt-in (NFR-PRIV-03).")
    webpush: WebPushCfg = WebPushCfg()
    people: list[PersonCfg] = Field(
        default=[], max_length=50,
        description="People who sign in through the proxy, with a display name and a role. Optional: webapp.users still works.",
    )

    @model_validator(mode="after")
    def _people_unique(self) -> "SystemCfg":
        ids: set[str] = set()
        logins: dict[str, str] = {}
        for person in self.people:
            if person.id in ids:
                raise ValueError(f"duplicate person id {person.id!r}")
            ids.add(person.id)
            for login in person.logins:
                key = login.casefold()
                if key in logins:
                    raise ValueError(f"the sign-in name {login!r} is given to both {logins[key]!r} and {person.id!r}")
                logins[key] = person.id
        return self

    @field_validator("timezone")
    @classmethod
    def _zone_exists(cls, v: str) -> str:
        if not tzrule.is_valid_zone(v):
            raise ValueError(f"unknown time zone {v!r}")
        try:
            tzrule.posix_tz(v)
        except ValueError as exc:
            raise ValueError(f"time zone {v!r} has no POSIX rule for the displays: {exc}") from None
        return v

    @model_validator(mode="after")
    def _unique_ids(self) -> "SystemCfg":
        for label, items in (
            ("camera", [c.id for c in self.cameras]),
            ("zone", [z.id for z in self.zones]),
            ("alert rule", [r.id for r in self.alert_rules]),
            ("alert target", [t.name for t in self.alert_targets]),
        ):
            seen: set[str] = set()
            for item in items:
                if item in seen:
                    raise ValueError(f"duplicate {label} id {item!r}")
                seen.add(item)
        targets = {t.name for t in self.alert_targets}
        zones = {z.id for z in self.zones}
        for rule in self.alert_rules:
            for name in rule.targets:
                if name not in targets:
                    raise ValueError(f"alert rule {rule.id!r} names the unknown target {name!r}")
            for zone in rule.required_zones:
                if zone not in zones:
                    raise ValueError(f"alert rule {rule.id!r} requires the unknown zone {zone!r}")
        return self

    @model_validator(mode="after")
    def _health_targets(self) -> "SystemCfg":
        targets = {t.name for t in self.alert_targets}
        for name in self.health.targets:
            if name not in targets:
                raise ValueError(f"health names the unknown alert target {name!r}")
        return self


# ---- esp_devices ----------------------------------------------------------------------------


class DeviceLiveCfg(Model):
    fit: Literal["contain", "cover"] = "contain"
    fps_max: int = Field(default=15, ge=1, le=15)
    quality: int = Field(default=60, ge=30, le=90)
    auto_open_doorbell: bool = Field(
        default=False,
        description="A doorbell press opens that camera's live view on this display (when nothing else runs). It closes "
        "after system.live.doorbell_s unless the screen is touched.",
    )


class DeviceScreenCfg(Model):
    sleep: str = Field(default="23:00-06:30", pattern=WINDOW_OR_EMPTY_PATTERN, description="Dim window, HH:MM-HH:MM in the system time zone; empty = never.")
    wake_on_motion: bool = Field(
        default=False,
        description="Wake the screen on an alert (a matched rule), not on raw motion, which would light it hundreds of times a day.",
    )


class EspAlertsCfg(Model):
    banner: bool = True
    banner_s: int = Field(default=20, ge=3, le=300, description="Seconds the banner stays.")
    chime: bool = True
    chime_volume: int = Field(default=45, ge=0, le=100)
    quiet: str = Field(default="22:00-07:00", pattern=WINDOW_OR_EMPTY_PATTERN, description="No chime in this window, HH:MM-HH:MM in the system time zone; empty = never quiet.")
    cameras: list[Ident] = Field(default=[], max_length=16, description="Cameras this display announces. Empty = all.")
    ring_s: int = Field(
        default=30, ge=5, le=3600,
        description="Fallback for how long a doorbell press keeps its tile highlighted unless tapped. Each camera's own "
        "'highlights.doorbell.s' (Settings, Cameras) wins; this is used only for a camera the display has no highlight settings for.",
    )
    hl_s: int = Field(
        default=30, ge=5, le=3600,
        description="Fallback for how long immediate movement or a fresh clip keeps its tile highlighted unless tapped. Each camera's own "
        "'highlights.motion.s' and 'highlights.clip.s' win; this is used only for a camera the display has no highlight settings for.",
    )


class EspDeviceCfg(Model):
    name: str = Field(default="Display", min_length=1, max_length=64)
    summary_cameras: list[Ident] = Field(
        default=[], max_length=16,
        description="Cameras on the summary screen, in order; the screen has 4 tiles. Empty = the first 4 visible cameras. "
        "Easier on the Cameras page.",
    )
    live: DeviceLiveCfg = Field(
        default=DeviceLiveCfg(),
        description="Live view on this display. Not used yet: live view needs the hub's Blink sign-in (milestone M3).",
    )
    screen: DeviceScreenCfg = DeviceScreenCfg()
    alerts: EspAlertsCfg = EspAlertsCfg()


# ---- webapp ---------------------------------------------------------------------------------


class RoleNames(Model):
    admin: str | list[str] = Field(default="admin", description="Role name(s) from the proxy that mean admin here.")
    viewer: str | list[str] = Field(default="viewer", description="Role name(s) from the proxy that mean viewer here.")
    family: str | list[str] = Field(default="family", description="Role name(s) from the proxy that mean family here (between viewer and admin).")

    def names(self, role: Role) -> set[str]:
        value = getattr(self, role)
        items = [value] if isinstance(value, str) else value
        return {i.strip().casefold() for i in items if i.strip()}


class WebappCfg(Model):
    public_url: str = Field(default="", max_length=200, description="Public address of the web app; alert links are built from it.")
    roles: RoleNames = RoleNames()
    users: dict[str, Role] = Field(default={}, description="Optional per-user roles, keyed by the proxy's user name or e-mail. For proxies that send no role header.")
    default_role: Literal["none", "viewer"] = Field(default="none", description="Role for a signed-in user with no recognised role. 'none' denies access.")
    trusted_proxies: list[str] = Field(default=[], description="Addresses or networks (CIDR) identity headers are accepted from. Empty = nobody.")
    allowed_origins: list[str] = Field(
        default=[], max_length=16,
        description="Extra origins (scheme://host[:port]) whose pages may change things here, for development. The app's own "
        "address (public_url, or the address the browser used) is always allowed; nothing else is.",
    )

    @field_validator("allowed_origins")
    @classmethod
    def _valid_origins(cls, v: list[str]) -> list[str]:
        out = []
        for item in v:
            parts = urlsplit(item.strip())
            if parts.scheme not in ("http", "https") or not parts.hostname or parts.path not in ("", "/") \
                    or parts.query or parts.fragment or parts.username or parts.password:
                raise ValueError(f"{item!r} is not an origin like https://host or http://host:port")
            out.append(f"{parts.scheme}://{parts.netloc.lower()}")
        return out

    @field_validator("public_url")
    @classmethod
    def _url_without_credentials(cls, v: str) -> str:
        if not v:
            return v
        parts = urlsplit(v)
        if parts.scheme not in ("http", "https") or not parts.netloc:
            raise ValueError("public_url must be an http(s) address")
        if parts.username or parts.password:
            raise ValueError("public_url must not contain credentials")
        return v.rstrip("/")

    @field_validator("trusted_proxies")
    @classmethod
    def _valid_networks(cls, v: list[str]) -> list[str]:
        out = []
        for item in v:
            try:
                out.append(str(ipaddress.ip_network(item.strip(), strict=False)))
            except ValueError:
                raise ValueError(f"{item!r} is not an address or network") from None
        return out


# ---- the document ---------------------------------------------------------------------------


class ConfigDoc(Model):
    version: int = Field(default=1, ge=1, description="Save counter, maintained by the hub. A hand edit need not change it.")
    system: SystemCfg = SystemCfg()
    esp_devices: dict[DeviceId, EspDeviceCfg] = {}
    webapp: WebappCfg = WebappCfg()

    @model_validator(mode="after")
    def _no_secrets(self) -> "ConfigDoc":
        def walk(node: object, where: str) -> None:
            if isinstance(node, str):
                if looks_like_secret(node):
                    raise ValueError(
                        f"{where} looks like a credential; secrets belong in the hub's private "
                        "secrets file and are referenced here by name"
                    )
            elif isinstance(node, dict):
                for key, value in node.items():
                    walk(value, f"{where}.{key}")
            elif isinstance(node, (list, tuple)):
                for index, value in enumerate(node):
                    walk(value, f"{where}[{index}]")

        walk(self.model_dump(mode="json", by_alias=True), "config")
        return self

    def camera(self, camera_id: str) -> CameraCfg | None:
        for cam in self.system.cameras:
            if cam.id == camera_id:
                return cam
        return None

    def cameras_sorted(self) -> list[CameraCfg]:
        return sorted(self.system.cameras, key=lambda c: (c.order, c.id))


def dump(doc: ConfigDoc) -> dict:
    """The document as plain JSON types, every default written out."""
    return doc.model_dump(mode="json", by_alias=True)


_SECRET_HINT = re.compile(r"(://[^/\s:@]+:[^/\s@]+@)|(xox[abp]-)|(hooks\.slack\.com/services/)", re.IGNORECASE)


def looks_like_secret(value: str) -> bool:
    """Catches the common ways a credential ends up pasted into the shared file."""
    return bool(_SECRET_HINT.search(value))
