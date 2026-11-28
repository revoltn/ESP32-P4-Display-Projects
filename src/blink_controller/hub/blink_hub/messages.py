"""WebSocket messages (technical approach 4.3). JSON text frames, discriminated by ``t``.

``contract/ws-messages.schema.json`` is generated from these models. Three sets:

- device -> hub on ``WS /api/v1/device/ws``: status (the heartbeat), cmd_result, journal;
- hub -> device on the same socket;
- hub -> web page on ``WS /api/v1/ws``.

Messages from a device tolerate unknown fields, so newer firmware can add figures without breaking
an older hub. Messages from the hub are closed: a field not listed here is never sent.
"""

from __future__ import annotations

from typing import Annotated, Literal, Union

from pydantic import BaseModel, ConfigDict, Field

BlinkState = Literal["ok", "needs_login", "unreachable", "not_configured"]
UsbState = Literal[
    "sd_init", "sd_error", "wait_host", "host_idle", "host_writing",
    "scanning", "uploading", "cleanup", "fs_unsupported",
]
CmdOp = Literal["reboot", "rescan", "usb_reconnect", "cleanup"]


class _FromDevice(BaseModel):
    model_config = ConfigDict(extra="allow")


class _FromHub(BaseModel):
    model_config = ConfigDict(extra="forbid")


# ---- device -> hub ----------------------------------------------------------------------------


class HeapFigures(_FromDevice):
    int_free: int | None = Field(default=None, description="Free internal RAM, bytes.")
    int_min: int | None = Field(default=None, description="Lowest free internal RAM since boot.")
    dma_largest: int | None = Field(default=None, description="Largest free DMA-capable block.")
    psram_free: int | None = None


class WifiFigures(_FromDevice):
    rssi: int | None = None


class UsbFigures(_FromDevice):
    state: UsbState | str | None = Field(default=None, description="Drive state machine state (technical approach 3.6).")
    idle_s: int | None = Field(default=None, description="Seconds since the Sync Module last wrote.")


class SdFigures(_FromDevice):
    ok: bool | None = None
    fs: str | None = Field(default=None, description="exfat, fat32 or none.")
    free_mb: int | None = None
    size_mb: int | None = None


class ClipFigures(_FromDevice):
    pending: int | None = None
    uploaded: int | None = None
    failed: int | None = None


class LiveFigures(_FromDevice):
    active: bool | None = None


class StatusMsg(_FromDevice):
    """The heartbeat, sent every 30 s."""

    t: Literal["status"]
    uptime: int | None = Field(default=None, description="Seconds since boot.")
    heap: HeapFigures | None = None
    wifi: WifiFigures | None = None
    usb: UsbFigures | None = None
    sd: SdFigures | None = None
    clips: ClipFigures | None = None
    live: LiveFigures | None = None


class CmdResultMsg(_FromDevice):
    """Answer to a ``cmd``."""

    t: Literal["cmd_result"]
    id: int
    ok: bool
    detail: str = ""


class JournalMsg(_FromDevice):
    """A line from the display's event journal worth keeping on the hub (USB reset, card error)."""

    t: Literal["journal"]
    code: str = Field(max_length=48)
    msg: str = Field(default="", max_length=300)
    level: Literal["info", "warn", "error"] = "info"
    ts: int | None = Field(default=None, description="When it happened, epoch seconds; omitted = now.")


DeviceToHub = Annotated[Union[StatusMsg, CmdResultMsg, JournalMsg], Field(discriminator="t")]


# ---- hub -> device and hub -> web ---------------------------------------------------------------


class HelloMsg(_FromHub):
    """Always the first message on a new socket."""

    t: Literal["hello"] = "hello"
    ts: int = Field(description="Hub time, epoch seconds.")
    hub_version: str
    config_etag: str
    blink: BlinkState


class PingMsg(_FromHub):
    """Sent when the socket has been quiet for 30 s, so a client's silence timer never fires."""

    t: Literal["ping"] = "ping"
    ts: int


class StillMsg(_FromHub):
    """A camera has a new latest still. ``etag`` matches ``GET /cameras`` and the still's ETag."""

    t: Literal["still"] = "still"
    camera: str
    etag: str


class EventMsg(_FromHub):
    """An event was recorded (a clip was archived, or a system event)."""

    t: Literal["event"] = "event"
    event: str
    kind: Literal["motion", "doorbell", "system"]
    camera: str | None = None
    ts: int
    src: Literal["clip", "push"] | None = Field(
        default=None, description="Where a camera event came from: a filed clip, or Blink's push channel. Absent for system events."
    )
    fresh: bool | None = Field(
        default=None,
        description="Present and true on a motion event from a clip whose recording ended within the last 3 minutes "
        "(FRESH_CLIP_S): the tile gets the quiet clip highlight. Absent otherwise, so an old backlog never highlights.",
    )


class EventUpdatedMsg(_FromHub):
    t: Literal["event_updated"] = "event_updated"
    event: str
    change: Literal["stills", "pinned", "reviewed", "deleted", "analysis"]


class AlertMsg(_FromHub):
    """A rule matched and was not held back. One per event, however many rules matched.

    The short members after ``event`` are optional so that hubs and firmware of different ages
    interoperate; their keys stay under 24 characters (older firmware rejects a whole message on a
    longer key) and the whole message under about 600 bytes (the display's receive buffer is 4096).
    """

    t: Literal["alert"] = "alert"
    camera: str
    kind: Literal["motion", "doorbell"]
    ts: int
    event: str
    label: str | None = Field(default=None, description="person, vehicle or animal; absent for a rule that matches any movement.")
    title: str | None = Field(default=None, max_length=96, description="Rendered by the hub from the rule's title template.")
    still: str | None = Field(default=None, description="Id of the event's best still; fetch it with GET /events/{event}/still.")
    etag: str | None = Field(default=None, description="ETag of that still.")
    rule: str | None = Field(default=None, description="Id of the first rule that fired.")


class DoorbellMsg(_FromHub):
    """A doorbell press, heard through Blink's push channel (spike H4): the tile gets the bell at once.

    ``event`` (optional, a short key) is the press's own event, so a displayed press and the alert for the
    same press are one announcement (the display and the web app both match on it).
    """

    t: Literal["doorbell"] = "doorbell"
    camera: str
    ts: int
    event: str | None = Field(default=None, description="The press's event id, when the hub recorded one.")


class MotionMsg(_FromHub):
    """Immediate movement, heard through Blink's push channel (about a second after Blink saw it).

    Quiet by design: the tile gets a green border and a one-line 'Movement' note for the camera's motion highlight
    time. No banner, no chime, no wake, no event record (the clip arrives 45-90 s later as an ordinary ``event``).
    The hub sends at most one per camera per 5 s and none for a camera whose motion highlight is off, or within
    30 s of a doorbell press at the same camera. Older firmware ignores an unknown type. Keys stay short.
    """

    t: Literal["motion"] = "motion"
    camera: str
    ts: int = Field(description="When Blink saw the movement, epoch seconds.")


class HealthMsg(_FromHub):
    """A health check changed level (health.py, plan 5.2): one message per change, and one when it clears.

    Quiet by design: the web app shows a small notice without sound and turns the header's shield amber or red; the
    full list is GET /health. Displays get it too, and today's firmware ignores the type (no firmware change needed).
    Keys stay short; the text is at most 200 characters.
    """

    t: Literal["health"] = "health"
    check: str = Field(description="Which check: display_offline, drive_removed, no_clips, blink_signin, push, battery, "
                       "share_space, card_space, detector, wifi.")
    level: Literal["ok", "warn", "bad"] = Field(description="The new level; ok = recovered.")
    was: Literal["ok", "warn", "bad"] | None = Field(default=None, description="The level announced before this one.")
    text: str = Field(max_length=200, description="One plain sentence.")
    ts: int


class ConfigChangedMsg(_FromHub):
    t: Literal["config_changed"] = "config_changed"
    etag: str


class ConfigRejectedMsg(_FromHub):
    """A hand edit of config.json failed validation; the last good version stays in force."""

    t: Literal["config_rejected"] = "config_rejected"
    errors: list[str]


class LiveMsg(_FromHub):
    """A live session's state (technical approach 5.6). Also the text message on a display's live video
    socket, sent on connect, on every change and every 5 s."""

    t: Literal["live"] = "live"
    sid: str
    camera: str | None = None
    state: Literal["starting", "streaming", "ended", "error"]
    reason: str = Field(default="", description="Why it ended: cap, stopped, preempted, blink_ended, no_video, stalled, relay_failed, ...")
    detail: str | None = Field(default=None, description="The reason in plain words, for the screen.")
    remaining_s: int | None = Field(default=None, description="Seconds left before the 5-minute cap; null until video flows.")


class BlinkMsg(_FromHub):
    t: Literal["blink"] = "blink"
    state: BlinkState


class CmdMsg(_FromHub):
    t: Literal["cmd"] = "cmd"
    id: int
    op: CmdOp


class OtaMsg(_FromHub):
    """A firmware image is available at ``GET /api/v1/device/firmware/{version}.bin``."""

    t: Literal["ota"] = "ota"
    version: str
    url: str
    sha256: str
    size: int


class DeviceMsg(_FromHub):
    """A display came online or went offline."""

    t: Literal["device"] = "device"
    id: str
    online: bool


HubToDevice = Annotated[
    Union[HelloMsg, PingMsg, StillMsg, EventMsg, AlertMsg, DoorbellMsg, MotionMsg, ConfigChangedMsg, LiveMsg, BlinkMsg, CmdMsg, OtaMsg,
          HealthMsg],
    Field(discriminator="t"),
]
HubToWeb = Annotated[
    Union[
        HelloMsg, PingMsg, StillMsg, EventMsg, EventUpdatedMsg, AlertMsg, DoorbellMsg, MotionMsg,
        ConfigChangedMsg, ConfigRejectedMsg, LiveMsg, BlinkMsg, DeviceMsg,
        HealthMsg,
    ],
    Field(discriminator="t"),
]

# Which hub messages go to which kind of socket.
DEVICE_TYPES = frozenset({"hello", "ping", "still", "event", "alert", "doorbell", "motion", "config_changed", "live", "blink", "cmd", "ota",
                          "health"})
WEB_TYPES = frozenset({
    "hello", "ping", "still", "event", "event_updated", "alert", "doorbell", "motion",
    "config_changed", "config_rejected", "live", "blink", "device",
    "health",
})
