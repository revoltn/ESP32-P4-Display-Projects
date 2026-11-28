"""The web listener: what the web app calls, behind the reverse proxy (technical approach 5.11, 6).

Every request and WebSocket upgrade on this listener passes ``ProxyAuth`` first: default deny.
Roles, ordered (kents_plan_v02 2.2): ``viewer`` may watch, browse, play clips, open live view and
mark events reviewed; ``family`` also snoozes, asks for a snapshot, pins, exports and talks; ``admin``
may do everything (FR-WEB-03). Each route names its lowest role with one ``access.Require``
dependency (``User``/``Viewer``, ``Family``, ``Admin``); ``check_routes`` refuses to build the app
when one has none. Security headers and the Origin rule: websec.py. Audit: access.py, audit.py.

``contract/web-api.openapi.yaml`` is generated from this file.
"""

from __future__ import annotations

import asyncio
import logging
import platform
import shutil
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Annotated, Any, Literal

from fastapi import Depends, FastAPI, Header, Query, Request
from fastapi import Path as FastApiPath
from fastapi.exceptions import RequestValidationError
from fastapi.openapi.utils import get_openapi
from fastapi.responses import FileResponse, JSONResponse, Response, StreamingResponse
from pydantic import BaseModel, ConfigDict, Field
from starlette.datastructures import Headers
from starlette.types import ASGIApp, Message, Receive, Scope, Send
from starlette.websockets import WebSocket

from . import API_PREFIX, __version__, messages, tzrule, websec
from . import audit as audit_store
from .access import Admin, Family, Require, Trail, Viewer, bind_trail, check_routes, demand, note, unbind_trail
from .api_common import (
    ApiError, api_error_handler, camera_list, error_response, etag_listed, quote_etag, run_socket, single_etag,
    still_response, validation_handler,
)
from .api_device import request_snapshot
from .api_push import PICTURE_PREFIX, PICTURE_ROUTE, add_push_routes
from .auth import AuthError, WebUser, find_person, identify, parse_networks, peer_trusted, role_rank
from .blink import BlinkUnavailable
from .config import ConfigConflict, ConfigInvalid
from .config_models import DEVICE_ID_PATTERN, ConfigDoc
from .detect import KINDS
from . import events as event_store
from . import export as exporter
from .events import CAMERA_KINDS, iso_local, iso_utc
from .hub import Hub
from .live import LiveRefused, serve_browser
from .talk import serve_talk

log = logging.getLogger(__name__)

# Routes without a declared role (check_routes skips them). /healthz is open to anyone. A notification's picture
# needs no identity: its signed link that expires in 10 minutes and names one event is the only gate (api_push.py),
# and ProxyAuth lets only a GET of exactly that shape through, and only from a trusted proxy.
OPEN_PATHS = frozenset({"/healthz", PICTURE_ROUTE})
# Files of the installable web app that need their own type and caching: the browser checks the worker for an
# update on every navigation, so it must never come from a cache, and it controls the whole site from the root.
APP_FILES: dict[str, tuple[str, dict[str, str]]] = {
    "sw.js": ("text/javascript", {"Cache-Control": "no-cache", "Service-Worker-Allowed": "/"}),
    "manifest.webmanifest": ("application/manifest+json", {"Cache-Control": "no-cache"}),
}


def is_picture_link(scope: Scope) -> bool:
    """A GET (or HEAD) of /api/v1/push/pic/<one path segment>: nothing else skips the identity check."""
    if scope["type"] != "http" or scope.get("method") not in ("GET", "HEAD"):
        return False
    path = scope["path"]
    rest = path[len(PICTURE_PREFIX):] if path.startswith(PICTURE_PREFIX) else ""
    return bool(rest) and "/" not in rest


def client_ip(peer: str | None, headers: Headers, user: WebUser) -> str | None:
    """For the audit log only, never for trust: the client as the trusted proxy reported it (the last
    X-Forwarded-For entry, which the proxy itself appended), else the peer."""
    if user.break_glass:
        return peer
    forwarded = headers.get("x-forwarded-for")
    if forwarded:
        last = forwarded.split(",")[-1].strip()
        if last:
            return last[:64]
    return (headers.get("x-real-ip") or "").strip()[:64] or peer


class ProxyAuth:
    """ASGI middleware: nothing on the web listener is reachable without an identity and a role.

    Then, in this order: the Origin rule (websec.py), the sign-in record and the request's audit
    trail (access.py), which is written when the answer starts.
    """

    def __init__(self, app: ASGIApp, hub: Hub) -> None:
        self.app = app
        self.hub = hub
        self._reported: set[str] = set()  # untrusted peers already logged once
        self._origins: set[str] = set()  # refused origins already logged once

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] not in ("http", "websocket") or (scope["type"] == "http" and scope["path"] in OPEN_PATHS):
            await self.app(scope, receive, send)
            return
        client = scope.get("client")
        peer = client[0] if client else None
        headers = Headers(scope=scope)
        if is_picture_link(scope):
            # A notification's picture: the signed, expiring link is the permission (api_push.py), checked by the
            # route. It must still come through the trusted proxy; an identity is not needed and not read, so
            # there is no sign-in record or audit row (a GET changes nothing; the Origin rule is for changes).
            if peer_trusted(peer, parse_networks([*self.hub.config.doc.webapp.trusted_proxies, *self.hub.trusted_proxies_extra()])):
                await self.app(scope, receive, send)
                return
        try:
            user = identify(
                peer=peer,
                headers=headers,
                webapp=self.hub.config.doc.webapp,
                extra_trusted=self.hub.trusted_proxies_extra(),
                break_glass_token=self.hub.settings.break_glass_token,
                people=self.hub.config.doc.system.people,
            )
        except AuthError as exc:
            if exc.code == "untrusted_peer" and peer not in self._reported and len(self._reported) < 64:
                # Once per address: during setup this names the address the proxy really arrives from.
                self._reported.add(str(peer))
                log.warning("web listener: refused a request from %s, which is not in webapp.trusted_proxies", peer)
            if scope["type"] == "websocket":
                await send({"type": "websocket.close", "code": 1008, "reason": exc.code})
                return
            await error_response(exc.status, exc.code, exc.detail)(scope, receive, send)
            return
        webapp = self.hub.config.doc.webapp
        websocket = scope["type"] == "websocket"
        allowed, origin = websec.check_origin(scope.get("method", "GET"), headers, public_url=webapp.public_url,
                                              allowed=webapp.allowed_origins, websocket=websocket)
        if not allowed:
            key = str(origin)
            if key not in self._origins and len(self._origins) < 64:
                self._origins.add(key)
                log.warning("web listener: refused a %s from the origin %s (not this app's address; see webapp.public_url "
                            "and webapp.allowed_origins)", "WebSocket" if websocket else scope.get("method"), key)
            if websocket:
                await send({"type": "websocket.close", "code": 1008, "reason": "bad_origin"})
                return
            await error_response(403, "bad_origin", "this request did not come from this app's own pages")(scope, receive, send)
            return
        ip = client_ip(peer, headers, user)
        state = scope.setdefault("state", {})
        state["user"] = user
        trail = Trail(user=user, ip=ip, peer=peer, method="WS" if websocket else scope.get("method", "GET"), path=scope["path"])
        state["audit"] = trail
        seen = {k: v for k, v in (("name", user.name), ("peer", peer if peer != ip else None),
                                  ("via", "break_glass" if user.break_glass else None)) if v}
        self.hub.audit.seen(user=user.user, role=user.role, ip=ip, detail=seen)

        async def tracked(message: Message) -> None:
            kind = message["type"]
            if kind == "http.response.start":
                trail.status = message["status"]
                trail.fallback(scope.get("route"))
                trail.record(self.hub.audit)
            elif kind == "websocket.accept":
                trail.status = 101
                trail.record(self.hub.audit)
            elif kind == "websocket.close" and trail.status is None:
                trail.status = 403  # closed before it opened: the handshake is refused
            await send(message)

        token = bind_trail(trail)
        try:
            await self.app(scope, receive, tracked)
        finally:
            unbind_trail(token)
            if not trail.written:
                if trail.status is None:
                    trail.status = 500
                trail.fallback(scope.get("route"))
                trail.record(self.hub.audit)


# ---- bodies -----------------------------------------------------------------------------------------


class Me(BaseModel):
    user: str
    name: str | None
    email: str | None
    role: Literal["admin", "family", "viewer"]
    break_glass: bool
    person: str | None = Field(default=None, description="The system.people id when the sign-in name is listed there; name is then that person's display name.")
    timezone: str
    public_url: str
    hub_version: str
    blink: messages.BlinkState
    caps: dict[str, bool]
    live_doorbell_s: int = Field(
        default=60,
        description="system.live.doorbell_s, for every role: seconds a live view opened by a doorbell press runs before it "
        "closes by itself (GET /config is admin-only).",
    )


class AuditRow(BaseModel):
    id: int
    ts: float = Field(description="Epoch seconds.")
    user: str = Field(description="The sign-in name as the proxy sent it; break-glass for the local admin.")
    name: str | None = Field(description="That person's display name from system.people, when listed.")
    role: str | None
    ip: str | None = Field(description="The client as the trusted proxy reported it (X-Forwarded-For), else the peer. Never used for trust.")
    action: str = Field(description="sign_in, role_changed, or the route's action, e.g. event_delete, config_patch, talk_start.")
    target: str | None = Field(description="What it was done to: an event, camera, display, secret name, live session, ...")
    detail: dict[str, Any] = Field(description="method, path, status, needs (the role the route asks for), refused, and the route's own fields. Never a secret value.")


class AuditPage(BaseModel):
    rows: list[AuditRow]
    next: int | None = Field(description="Pass as before= for the next (older) page; null at the end.")
    users: list[str] = Field(description="Every user in the log, for the filter.")
    actions: list[str] = Field(description="Every action in the log, for the filter.")
    keep_days: int = Field(description="Rows older than this are pruned by the retention sweep.")


class TimelineLabel(BaseModel):
    label: Literal["person", "vehicle", "animal"]
    score: float = Field(description="The detector's best score for this kind in the clip, 0 to 1.")


class TimelineEvent(BaseModel):
    """One bar on the timeline: only what the page draws and its hover card shows."""

    id: str
    camera: str | None
    start: float = Field(description="Epoch seconds.")
    end: float = Field(description="Epoch seconds; the clip's end, or the start for an event without a length (a doorbell press).")
    kind: Literal["motion", "doorbell"]
    source: str = Field(description="clip or push.")
    labels: list[TimelineLabel] = Field(description="What the detector saw, strongest first; empty = nothing found or not analysed.")
    analysis: Literal["done", "running", "skipped", "none"] = Field(description="Whether the detector looked at the clip.")
    alert: bool = Field(description="An alert rule fired for it (an alerts row with fired = 1; held-back matches do not count).")
    title: str | None = Field(description="The first fired alert's title, else null.")
    thumb: bool = Field(description="GET /events/{id}/thumb has a picture.")
    clip: bool = Field(description="GET /events/{id}/clip has a clip to play.")


class TimelineResponse(BaseModel):
    since: float = Field(description="The range asked for, epoch seconds: events overlapping [since, until).")
    until: float
    now: float = Field(description="The hub's clock, epoch seconds.")
    timezone: str = Field(description="system.timezone: the zone every time on screen uses.")
    cap: int = Field(description="The most rows one answer holds.")
    truncated: bool = Field(description="More events overlap the range than were returned (the newest are kept, or the oldest with order=asc).")
    counts: dict[str, int] = Field(description="Events per camera id in the range, all of them even when truncated.")
    events: list[TimelineEvent]


class HealthCheck(BaseModel):
    """One check of the health watch (health.py)."""

    id: str = Field(description="display_offline, drive_removed, no_clips, blink_signin, push, battery, share_space, card_space, detector or wifi.")
    title: str
    level: Literal["ok", "warn", "bad", "unknown", "off"] = Field(
        description="ok; warn (amber); bad (red); unknown = the hub cannot tell (never alerts); off = switched off in system.health."
    )
    text: str = Field(description="One plain sentence.")
    since: float | None = Field(description="Epoch seconds since the check has been at this level; null = changed since the last round.")


class HealthResponse(BaseModel):
    level: Literal["ok", "warn", "bad"] = Field(description="The worst level of all checks (unknown and off do not count).")
    alerts: bool = Field(description="system.health.enabled: whether changes are sent as alerts.")
    checked_at: float | None = Field(description="When the hub last ran the checks (every minute), epoch seconds; null before the first round.")
    now: float
    checks: list[HealthCheck]


class ExportFile(BaseModel):
    path: str = Field(description="Where it goes in the export: <camera>/<YYYY-MM-DD>/<HH-MM-SS>_<what>.mp4 (.webp thumbnail, .jpg still), or export.csv / index.html.")
    kind: Literal["clip", "still", "thumb", "meta"]
    size: int
    sha256: str | None = Field(description="Clips: the SHA-256 recorded when the clip was filed.")
    event: str | None
    camera: str | None
    url: str | None = Field(description="Where the web app fetches it for a folder export; null for export.csv and index.html (see meta).")


class ExportPlan(BaseModel):
    since: float
    until: float
    timezone: str
    cameras: list[str]
    stills: bool
    clips: int
    presses: int = Field(description="Doorbell presses in the range: rows in export.csv without a file.")
    missing: int = Field(description="Clips the database lists but the share no longer holds (not exported).")
    clip_bytes: int
    total_bytes: int
    cap_bytes: int = Field(description="system.export.max_gb in bytes: a bigger export is refused.")
    confirm_bytes: int = Field(description="Above this the web app asks before starting.")
    over_cap: bool
    files: list[ExportFile]
    meta: dict[str, str] | None = Field(description="With meta=true: the text of export.csv and index.html, for a folder export.")


class ExportLog(BaseModel):
    model_config = ConfigDict(extra="forbid")

    since: float
    until: float
    cameras: list[str] = Field(max_length=64)
    files: int = Field(ge=0)
    bytes: int = Field(ge=0)
    written: int = Field(ge=0, description="Files written (the rest were already there or were not reached).")
    finished: bool


class EventPatch(BaseModel):
    model_config = ConfigDict(extra="forbid")

    pinned: bool | None = Field(default=None, description="Family and admin. A pinned event is never deleted by retention.")
    reviewed: bool | None = Field(default=None, description="Adds or removes the caller in reviewed_by.")


class SnoozeBody(BaseModel):
    model_config = ConfigDict(extra="forbid")

    scope: str = Field(max_length=80, description="all, camera:<id> or rule:<id>.")
    minutes: int | None = Field(default=None, ge=1, le=60 * 24 * 14, description="Snooze for this long from now.")
    until: float | None = Field(default=None, description="Or until this time, epoch seconds. Give one of the two.")


class MarkAllBody(BaseModel):
    model_config = ConfigDict(extra="forbid")

    before: float | None = Field(default=None, description="Epoch seconds; omitted = now. Events at or before it count as read for the caller.")


class NewDevice(BaseModel):
    model_config = ConfigDict(extra="forbid")

    id: str = Field(pattern=DEVICE_ID_PATTERN)
    name: str | None = Field(default=None, max_length=64)


class DeviceCmd(BaseModel):
    model_config = ConfigDict(extra="forbid")

    op: messages.CmdOp


class SecretValue(BaseModel):
    model_config = ConfigDict(extra="forbid")

    value: str = Field(min_length=1, max_length=2000)


class LoginComplete(BaseModel):
    model_config = ConfigDict(extra="forbid")

    callback_url: str = Field(max_length=4000)


class PinBody(BaseModel):
    model_config = ConfigDict(extra="forbid")

    pin: str = Field(pattern=r"^[0-9]{4,10}$", description="The PIN Blink sent by text message or e-mail.")


class LiveOpen(BaseModel):
    model_config = ConfigDict(extra="forbid")

    camera: str = Field(max_length=64, description="A camera id from GET /cameras.")


def changed_sections(patch: Any) -> list[str]:
    """Which parts of the configuration a merge patch touches, for the audit log (names only, no values)."""
    if not isinstance(patch, dict):
        return ["(whole document)"]
    out: list[str] = []
    for key, value in patch.items():
        if isinstance(value, dict) and value and key in ("system", "webapp", "esp_devices"):
            out += [f"{key}.{sub}" for sub in value]
        else:
            out.append(str(key))
    return sorted(out)[:50]


def _parse_time(value: str | None, name: str) -> float | None:
    if value is None or value == "":
        return None
    try:
        return float(value)
    except ValueError:
        pass
    try:
        parsed = datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        raise ApiError(400, "bad_time", f"{name} must be epoch seconds or ISO 8601") from None
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=timezone.utc)
    return parsed.timestamp()


# Every route declares its lowest allowed role with one of these (access.py): Viewer (= User), Family, Admin.
User = Viewer
# Who may export: export.EXPORT_ROLES, the one place to change it. The ZIP is a GET, so it asks for its audit row.
EXPORT_MIN_ROLE = min(exporter.EXPORT_ROLES, key=role_rank)
Exporter = Annotated[WebUser, Depends(Require(EXPORT_MIN_ROLE, code="export_not_allowed"))]
ZipExporter = Annotated[WebUser, Depends(Require(EXPORT_MIN_ROLE, code="export_not_allowed", action="export_zip", audit=True))]
Talker = Annotated[WebUser, Depends(Require("family", action="talk_start", audit=True))]
# Where things live on the network (storage paths, the share's network path, display addresses): family and up.
# A viewer still gets the rest of the answer; these fields are left out (storage) or null (paths, addresses).
ADDRESSES_MIN_ROLE = "family"


def hide_addresses(device: dict[str, Any], user: WebUser) -> dict[str, Any]:
    """A display as the API gives it, with its address null for a role below ADDRESSES_MIN_ROLE."""
    if device is not None and not user.at_least(ADDRESSES_MIN_ROLE):
        device["ip"] = None
    return device
ExportFrom = Annotated[str | None, Query(alias="from", description="Start, inclusive: epoch seconds or ISO 8601.")]
ExportTo = Annotated[str | None, Query(description="End, exclusive. At most 31 days after from.")]
ExportCameras = Annotated[list[str] | None, Query(description="Camera ids; repeat or comma-separate. Default: the cameras shown on the dashboard.")]

WEB_WS = {
    f"{API_PREFIX}/ws": {
        "description": (
            "Live updates for open pages. Same login as every request (the proxy's identity "
            "headers from a trusted peer); refused with 1008 otherwise. The hub's first message "
            "is `hello`; `ping` follows any 30 s of quiet. Messages are hints to refetch from the "
            "REST API; a page that reconnects has lost nothing."
        ),
        "client_to_server": None,
        "server_to_client": {"$ref": "ws-messages.schema.json#/$defs/HubToWeb"},
    },
    f"{API_PREFIX}/live/{{sid}}/ts": {
        "description": (
            "A camera's live view as MPEG-TS (H.264 video as Blink sends it, AAC sound), binary messages only, "
            "each a whole number of 188-byte packets; stream headers repeat every 0.1 s, so playing can start "
            "anywhere (the web app uses mpegts.js). Open within 10 s of POST /live. The session's state "
            "arrives as `live` messages on /api/v1/ws. Closing this socket leaves the session; a viewer that "
            "falls 2 MB behind is dropped."
        ),
        "client_to_server": None,
        "server_to_client": None,
    },
    f"{API_PREFIX}/live/{{sid}}/talk": {
        "description": (
            "EXPERIMENTAL talk to the camera, offered when POST /live answered talk: true (family and admin; a viewer's "
            "upgrade is refused, 1008 family_required, and POST /live answers talk: false to a viewer). One talker per "
            "live view (a second gets state error, reason talk_busy, then close 1008). The microphone starts "
            "muted and nothing goes to Blink until the client sends {\"t\":\"mic\",\"on\":true} while the "
            "picture is streaming. Binary messages are PCM, 16 kHz mono s16le, 20 ms (640 bytes) each, used "
            "only while the microphone is on; {\"t\":\"mic\",\"on\":false} mutes it. The hub answers with "
            "{\"t\":\"talk\",\"state\":\"muted\"|\"arming\"|\"live\"|\"error\",\"reason\"?,\"detail\"?,"
            "\"camera_answered\"?}. The hub encodes AAC-LC (louder by system.live.talk_gain_db or the camera's "
            "talk_gain_db) and sends it on the live view's relay connection with the uplink variant pts90k, heard "
            "at a Blink Video Doorbell on 2026-11-28. Admins only: the first message lists the uplink variants "
            "(variants, variant) and the camera's loudness (gain, gain_from, gain_max), and an unmute may carry "
            "\"variant\" and \"gain\" (dB, 0-24) for that unmute; a viewer's are ignored. Talk ends with the live view."
        ),
        "client_to_server": None,
        "server_to_client": None,
    },
}


def _web_openapi(app: FastAPI) -> dict[str, Any]:
    if app.openapi_schema:
        return app.openapi_schema
    schema = get_openapi(title=app.title, version=app.version, description=app.description, routes=app.routes)
    schema["x-identity-headers"] = {
        "trusted_from": "webapp.trusted_proxies in config.json (plus BLINK_HUB_TRUSTED_PROXIES); checked before any header is read",
        "headers": ["Remote-User", "Remote-Email", "Remote-Name", "Remote-Role"],
        "rules": [
            "No Remote-User and no Remote-Email: 401 no_identity",
            "No recognised role: 403 no_role (webapp.default_role is 'none')",
            "Roles, ordered: viewer < family < admin. A route for a higher role answers 403 <role>_required",
            "POST, PUT, PATCH, DELETE and WebSocket upgrades from another origin: 403 bad_origin (websec.py)",
            "A repeated identity header: 401 ambiguous_identity",
            "Names match exactly in the hyphenated form; Remote_User and the like are ignored",
        ],
    }
    schema["x-websockets"] = WEB_WS
    app.openapi_schema = schema
    return schema


def create_web_app(hub: Hub) -> FastAPI:
    app = FastAPI(
        title="blink-hub web API",
        version=__version__,
        description=(
            "What the web app calls. The listener accepts requests only from the reverse proxy "
            "(`webapp.trusted_proxies`), which supplies `Remote-User`, `Remote-Email`, `Remote-Name` "
            "and `Remote-Role`. Errors are `{\"error\": <word>, \"detail\": <text>}`.\n\n"
            "Live updates: `WS /api/v1/ws` (see `ws-messages.schema.json`, hub -> web)."
        ),
        docs_url=None, redoc_url=None, openapi_url=None,
    )
    app.add_exception_handler(ApiError, api_error_handler)
    app.add_exception_handler(RequestValidationError, validation_handler(422))
    app.add_middleware(ProxyAuth, hub=hub)
    # Added last, so it is the outermost: its headers reach every answer, the gate's refusals included.
    app.add_middleware(websec.SecurityHeaders, public_url=lambda: hub.config.doc.webapp.public_url)
    app.state.hub = hub
    app.openapi = lambda: _web_openapi(app)  # type: ignore[method-assign]

    P = API_PREFIX

    def display_name(login: str | None) -> str | None:
        """A sign-in name as people read it: the system.people display name, else the name itself."""
        if not login:
            return login
        person = find_person(hub.config.doc.system.people, login, None)
        return person.name if person is not None else login

    def with_names(snoozes: list[dict[str, Any]]) -> list[dict[str, Any]]:
        return [s | {"by_name": display_name(s.get("by"))} for s in snoozes]

    def event_json(row, user: WebUser | None = None) -> dict[str, Any]:
        system = hub.config.doc.system
        out = hub.events.to_api(
            row, zone=system.timezone,
            retention_days={"alert": system.retention.alert_days, "detection": system.retention.detection_days},
            share_network_path=system.share_network_path,
            user=user.user if user else None, read_before=hub.events.read_before(user.user) if user else 0.0,
        )
        if isinstance(out.get("reviewed_by"), list):
            out["reviewed_by_names"] = [display_name(u) for u in out["reviewed_by"]]
        return out

    def event_row(event_id: str):
        row = hub.events.get_row(event_id)
        if row is None:
            raise ApiError(404, "no_event", "unknown event")
        return row

    @app.get("/healthz", include_in_schema=False)
    async def healthz() -> dict[str, Any]:
        return {"ok": True, "version": __version__}

    # ---- session ------------------------------------------------------------------------------------

    @app.get(f"{P}/me", response_model=Me, tags=["session"], summary="Who the proxy says you are, and your role here")
    async def me(user: User) -> Me:
        doc = hub.config.doc
        return Me(
            user=user.user, name=user.name, email=user.email, role=user.role, break_glass=user.break_glass, person=user.person,  # type: ignore[arg-type]
            timezone=doc.system.timezone, public_url=doc.webapp.public_url, hub_version=__version__,
            blink=hub.blink.state, caps=hub.blink.caps, live_doorbell_s=doc.system.live.doorbell_s,
        )

    # ---- cameras ------------------------------------------------------------------------------------

    @app.get(f"{P}/cameras", tags=["cameras"], summary="Cameras in dashboard order with latest still, status and unreviewed count")
    async def cameras(user: User) -> dict[str, Any]:
        return {"cameras": camera_list(hub, for_web=True, user=user.user), "blink": hub.blink.state}

    @app.get(f"{P}/cameras/{{camera_id}}/still", tags=["cameras"],
             summary="The camera's latest still; sized on request; ETag changes when a new still arrives",
             responses={200: {"content": {"image/jpeg": {}, "image/webp": {}}}, 304: {"description": "Not modified"}})
    async def camera_still(
        camera_id: str, request: Request, user: User,
        w: Annotated[int | None, Query(ge=16, le=4096)] = None,
        h: Annotated[int | None, Query(ge=16, le=4096)] = None,
        fit: Annotated[Literal["cover", "contain", "inside"], Query()] = "inside",
        q: Annotated[int, Query(ge=20, le=95)] = 82,
        fmt: Annotated[Literal["jpeg", "webp"], Query()] = "jpeg",
    ) -> Response:
        if hub.config.doc.camera(camera_id) is None:
            raise ApiError(404, "no_camera", "unknown camera")
        return await still_response(hub, request, hub.media.latest_still(camera_id), width=w, height=h, fit=fit, rot=0, quality=q, fmt=fmt)

    @app.post(f"{P}/cameras/{{camera_id}}/still/refresh", status_code=202, tags=["cameras"],
              summary="Ask Blink for a fresh snapshot (wakes the camera; family and admin). 503 while no Blink client is configured")
    async def camera_refresh(camera_id: str, user: Family) -> Response:
        return await request_snapshot(hub, camera_id)

    # ---- events -------------------------------------------------------------------------------------

    @app.get(f"{P}/events", tags=["events"], summary="Events, newest first, with filters and cursor paging")
    async def events_list(
        user: User,
        camera: Annotated[list[str] | None, Query(description="Camera id; repeat or comma-separate for several.")] = None,
        kind: Annotated[str, Query(description="camera (motion + doorbell, the default), motion, doorbell, system, all; comma-separated.")] = "camera",
        from_: Annotated[str | None, Query(alias="from", description="Start of the range, inclusive: epoch seconds or ISO 8601.")] = None,
        to: Annotated[str | None, Query(description="End of the range, exclusive.")] = None,
        pinned: bool | None = None,
        reviewed: bool | None = None,
        severity: Literal["alert", "detection"] | None = None,
        label: Annotated[list[str] | None, Query(description="person, vehicle or animal; repeat or comma-separate for several (any of them).")] = None,
        unread: Annotated[bool | None, Query(description="true = only what the caller has not read (newer than their mark-all-reviewed and not reviewed by them); false = the rest.")] = None,
        limit: Annotated[int, Query(ge=1, le=200)] = 50,
        cursor: Annotated[str | None, Query(description="next_cursor from the previous page.")] = None,
    ) -> dict[str, Any]:
        kinds: set[str] = set()
        for item in kind.split(","):
            item = item.strip().lower()
            if item == "camera":
                kinds.update(CAMERA_KINDS)
            elif item == "all":
                kinds.update((*CAMERA_KINDS, "system"))
            elif item in (*CAMERA_KINDS, "system"):
                kinds.add(item)
            elif item:
                raise ApiError(400, "bad_kind", f"unknown kind {item!r}")
        cameras_wanted = [c.strip() for item in (camera or []) for c in item.split(",") if c.strip()]
        before = None
        if cursor:
            ts_text, _, event_id = cursor.partition("~")
            try:
                before = (float(ts_text), event_id)
            except ValueError:
                raise ApiError(400, "bad_cursor", "cursor is not one this hub issued") from None
        labels_wanted = [c.strip().lower() for item in (label or []) for c in item.split(",") if c.strip()]
        bad = [k for k in labels_wanted if k not in KINDS]
        if bad:
            raise ApiError(400, "bad_label", f"unknown label {bad[0]!r}; use person, vehicle or animal")
        rows = hub.events.list_rows(
            kinds=sorted(kinds), cameras=cameras_wanted or None, since=_parse_time(from_, "from"), until=_parse_time(to, "to"),
            pinned=pinned, reviewed=reviewed, severity=severity, labels=labels_wanted or None,
            unread_for=user.user if unread is not None else None, unread=bool(unread), before=before, limit=limit + 1,
        )
        more = len(rows) > limit
        rows = rows[:limit]
        next_cursor = f"{rows[-1]['ts']!r}~{rows[-1]['id']}" if more and rows else None
        return {"events": [event_json(r, user) for r in rows], "next_cursor": next_cursor}

    @app.get(f"{P}/timeline", response_model=TimelineResponse, tags=["events"],
             summary="Camera events overlapping a time range, compact, for the timeline page (any role)")
    async def timeline(
        user: User,
        from_: Annotated[str | None, Query(alias="from", description="Start of the range: epoch seconds or ISO 8601. Default: 24 h before `to`.")] = None,
        to: Annotated[str | None, Query(description="End of the range, exclusive. Default: now.")] = None,
        camera: Annotated[list[str] | None, Query(description="Camera id; repeat or comma-separate for several. Default: all.")] = None,
        order: Annotated[Literal["desc", "asc"], Query(description="desc (newest first, the default) or asc; decides which end a cut keeps.")] = "desc",
        limit: Annotated[int | None, Query(ge=1, le=event_store.TIMELINE_CAP, description="At most this many rows (default and maximum: the cap).")] = None,
    ) -> TimelineResponse:
        now = time.time()
        until = _parse_time(to, "to")
        until = now if until is None else until
        since = _parse_time(from_, "from")
        since = until - 86400 if since is None else since
        if until <= since:
            raise ApiError(400, "bad_range", "to must be after from")
        if until - since > event_store.TIMELINE_MAX_SPAN_S:
            raise ApiError(400, "bad_range", f"the range may be at most {event_store.TIMELINE_MAX_SPAN_S // 86400} days")
        cap = event_store.TIMELINE_CAP
        wanted = min(limit or cap, cap)
        cameras_wanted = [c.strip() for item in (camera or []) for c in item.split(",") if c.strip()]
        rows, counts = await asyncio.to_thread(
            hub.events.timeline_rows, since=since, until=until, cameras=cameras_wanted or None, limit=wanted + 1, ascending=order == "asc",
        )
        return TimelineResponse(
            since=since, until=until, now=now, timezone=hub.config.doc.system.timezone, cap=cap,
            truncated=len(rows) > wanted, counts=counts,
            events=[TimelineEvent(**(r | {"labels": [x for x in r["labels"] if x["label"] in KINDS]})) for r in rows[:wanted]],
        )

    # ---- export to a USB drive (kents_plan_v02 3.3) --------------------------------------------------

    async def export_plan_for(from_: str | None, to: str | None, camera: list[str] | None, stills: bool) -> exporter.Plan:
        since, until = _parse_time(from_, "from"), _parse_time(to, "to")
        if since is None or until is None:
            raise ApiError(400, "bad_range", "give from and to")
        if until <= since:
            raise ApiError(400, "bad_range", "to must be after from")
        if until - since > event_store.TIMELINE_MAX_SPAN_S:
            raise ApiError(400, "bad_range", f"the range may be at most {event_store.TIMELINE_MAX_SPAN_S // 86400} days")
        cameras_wanted = [c.strip() for item in (camera or []) for c in item.split(",") if c.strip()]
        return await asyncio.to_thread(exporter.build, hub, since=since, until=until, cameras=cameras_wanted or None, stills=stills)

    def cap_bytes() -> int:
        return int(hub.config.doc.system.export.max_gb * 1024**3)

    @app.get(f"{P}/export/plan", response_model=ExportPlan, tags=["export"],
             summary="What an export of a range would hold: the files with sizes and hashes, totals, the cap (family and admin)")
    async def export_plan(
        user: Exporter, from_: ExportFrom = None, to: ExportTo = None, camera: ExportCameras = None,
        stills: Annotated[bool, Query(description="Add the best still of each clip as a .jpg.")] = False,
        meta: Annotated[bool, Query(description="Include the text of export.csv and index.html.")] = False,
    ) -> ExportPlan:
        plan = await export_plan_for(from_, to, camera, stills)
        cap = cap_bytes()
        return ExportPlan(
            since=plan.since, until=plan.until, timezone=plan.zone, cameras=plan.cameras, stills=plan.stills,
            clips=plan.clips, presses=plan.presses, missing=plan.missing, clip_bytes=plan.clip_bytes, total_bytes=plan.total_bytes,
            cap_bytes=cap, confirm_bytes=exporter.CONFIRM_BYTES, over_cap=plan.total_bytes > cap,
            files=[ExportFile(path=i.path, kind=i.kind, size=i.size, sha256=i.sha256, event=i.event, camera=i.camera, url=i.url) for i in plan.items],  # type: ignore[arg-type]
            meta=plan.meta() if meta else None,
        )

    @app.get(f"{P}/export.zip", tags=["export"],
             summary="The export as one ZIP, streamed (stored, ZIP64, no temporary file). Same query as /export/plan (family and admin)",
             responses={200: {"content": {"application/zip": {}}}, 413: {"description": "Bigger than system.export.max_gb"}})
    async def export_zip(
        user: ZipExporter, from_: ExportFrom = None, to: ExportTo = None, camera: ExportCameras = None, stills: bool = False,
    ) -> Response:
        plan = await export_plan_for(from_, to, camera, stills)
        note(target=",".join(plan.cameras), since=plan.since, until=plan.until, clips=plan.clips, bytes=plan.total_bytes, stills=plan.stills)
        if plan.total_bytes > cap_bytes():
            raise ApiError(413, "export_too_big", f"the export would be {plan.total_bytes} bytes; the cap is {cap_bytes()} (system.export.max_gb)")
        hub.events.record_system(
            "export",
            f"{user.label} exported {plan.clips} clips ({plan.total_bytes // (1024 * 1024)} MB) as a ZIP, "
            f"{iso_local(plan.since, plan.zone)} to {iso_local(plan.until, plan.zone)}, cameras {', '.join(plan.cameras)}",
            data={"who": user.user, "via": "zip", "since": plan.since, "until": plan.until, "cameras": plan.cameras,
                  "files": len(plan.items), "clips": plan.clips, "bytes": plan.total_bytes, "stills": plan.stills},
        )
        return StreamingResponse(
            exporter.stream_zip(plan), media_type="application/zip",
            headers={"Content-Disposition": f'attachment; filename="{exporter.zip_name(plan)}"', "Cache-Control": "no-store"},
        )

    @app.post(f"{P}/export/log", status_code=204, tags=["export"],
              summary="The web app reports a folder export (written by the browser) for the hub's log (family and admin)")
    async def export_log(body: ExportLog, user: Exporter) -> Response:
        zone = hub.config.doc.system.timezone
        note(target=",".join(body.cameras), since=body.since, until=body.until, files=body.files, written=body.written,
             bytes=body.bytes, finished=body.finished)
        hub.events.record_system(
            "export",
            f"{user.label} exported {body.written} of {body.files} files ({body.bytes // (1024 * 1024)} MB) to a folder"
            f"{'' if body.finished else ' (stopped before the end)'}, {iso_local(body.since, zone)} to {iso_local(body.until, zone)}, "
            f"cameras {', '.join(body.cameras)}",
            data={"who": user.user, "via": "folder", **body.model_dump()},
        )
        return Response(status_code=204)

    @app.post(f"{P}/events/mark-all-reviewed", tags=["events"],
              summary="Count everything up to now (or ?before) as read for the caller; per user, nothing is changed on the events")
    async def events_mark_all_reviewed(user: User, body: MarkAllBody | None = None) -> dict[str, Any]:
        before = body.before if body and body.before is not None else time.time()
        note(before=before)
        mark = hub.events.mark_all_read(user.user, before)
        return {"read_before": mark, "unread": hub.events.unread_count(user.user), "unread_alerts": hub.events.unread_count(user.user, severity="alert")}

    @app.get(f"{P}/events/{{event_id}}", tags=["events"], summary="One event with its clip, stills and analysis")
    async def event_get(event_id: str, user: User) -> dict[str, Any]:
        return event_json(event_row(event_id), user)

    @app.patch(f"{P}/events/{{event_id}}", tags=["events"], summary="Pin or unpin (family and admin); mark reviewed or not (any role)")
    async def event_patch(event_id: str, body: EventPatch, user: User) -> dict[str, Any]:
        note(**{k: v for k, v in body.model_dump().items() if v is not None})
        event_row(event_id)
        if body.pinned is not None:
            demand(user, "family", "pinning")
            hub.events.set_pinned(event_id, body.pinned)
        if body.reviewed is not None:
            hub.events.set_reviewed(event_id, user.user, body.reviewed)
        return event_json(event_row(event_id), user)

    @app.delete(f"{P}/events/{{event_id}}", status_code=204, tags=["events"], summary="Delete an event with its clip and stills (admin)")
    async def event_delete(event_id: str, user: Admin) -> Response:
        row = event_row(event_id)
        note(camera=row["camera_id"], kind=row["kind"], at=row["ts"])
        await asyncio.to_thread(hub.retention.delete_event, event_id)
        return Response(status_code=204)

    @app.get(f"{P}/events/{{event_id}}/clip", tags=["events"],
             summary="The clip: plays inline with HTTP Range; ?download=1 saves it under its file name",
             responses={200: {"content": {"video/mp4": {}}}, 206: {"description": "Partial content"}, 416: {"description": "Range not satisfiable"}})
    async def event_clip(event_id: str, user: User, download: bool = False) -> Response:
        row = event_row(event_id)
        clip = hub.db.one("SELECT * FROM clips WHERE id=?", (row["clip_id"],)) if row["clip_id"] is not None else None
        if clip is None or not clip["rel_path"] or clip["deleted_at"] is not None:
            raise ApiError(404, "no_clip", "this event has no clip")
        path = hub.settings.share_dir / clip["rel_path"]
        if not path.is_file():
            raise ApiError(404, "clip_gone", "the clip's file is no longer on the share")
        return FileResponse(
            path, media_type="video/mp4", filename=path.name,
            content_disposition_type="attachment" if download else "inline",
            headers={"Cache-Control": "private, max-age=3600"},
        )

    @app.get(f"{P}/events/{{event_id}}/thumb", tags=["events"], summary="The event's thumbnail: WebP, 320x180",
             responses={200: {"content": {"image/webp": {}}}})
    async def event_thumb(event_id: str, user: User) -> Response:
        event_row(event_id)
        path = hub.media.thumb_path(event_id)
        if not path.is_file():
            raise ApiError(404, "no_thumb", "this event has no thumbnail (yet)")
        return FileResponse(path, media_type="image/webp", headers={"Cache-Control": "private, max-age=604800"})

    @app.get(f"{P}/stills/{{still_id}}", tags=["events"], summary="One still by id; sized on request",
             responses={200: {"content": {"image/jpeg": {}, "image/webp": {}}}, 304: {"description": "Not modified"}})
    async def still_get(
        still_id: str, request: Request, user: User,
        w: Annotated[int | None, Query(ge=16, le=4096)] = None,
        h: Annotated[int | None, Query(ge=16, le=4096)] = None,
        fit: Annotated[Literal["cover", "contain", "inside"], Query()] = "inside",
        q: Annotated[int, Query(ge=20, le=95)] = 82,
        fmt: Annotated[Literal["jpeg", "webp"], Query()] = "jpeg",
    ) -> Response:
        still = hub.media.still(still_id)
        if still is None:
            raise ApiError(404, "no_still", "unknown still")
        return await still_response(hub, request, still, width=w, height=h, fit=fit, rot=0, quality=q, fmt=fmt,
                                    cache_control="private, max-age=604800")

    # ---- system page --------------------------------------------------------------------------------

    @app.get(f"{P}/system", tags=["system"], summary="System page data: hub, share usage, Blink state, displays, config, pipeline")
    async def system(user: User) -> dict[str, Any]:
        s = hub.settings
        doc = hub.config.doc
        now = time.time()
        try:
            usage = shutil.disk_usage(s.share_dir)
            total, free = usage.total, usage.free
        except OSError:
            total = free = None
        last_clip = hub.db.scalar("SELECT MAX(completed_at) FROM clips WHERE state='complete'")
        counts = {r["state"]: r["n"] for r in hub.db.all("SELECT state, COUNT(*) AS n FROM clips GROUP BY state")}
        addresses = user.at_least(ADDRESSES_MIN_ROLE)
        out = {
            "hub": {
                "version": __version__, "started_at": iso_utc(hub.started_at),
                "uptime_s": int(now - hub.started_at) if hub.started_at else 0,
                "python": platform.python_version(), "ffmpeg": hub.tools.get("ffmpeg"), "ffprobe": hub.tools.get("ffprobe"),
            },
            "time": {
                "now": int(now), "utc": iso_utc(now), "local": iso_local(now, doc.system.timezone),
                "timezone": doc.system.timezone, "tz_posix": tzrule.posix_tz(doc.system.timezone),
            },
            "share": {
                "network_path": (doc.system.share_network_path or None) if addresses else None,
                "total_bytes": total, "free_bytes": free,
                "library_bytes": hub.retention.library_bytes(),
                "cap_bytes": int(doc.system.retention.share_cap_gb * 1024**3),
                "clips": hub.retention.clip_count(),
                "events": int(hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind <> 'system'")),
                "last_clip_at": iso_utc(last_clip),
                "last_sweep": hub.retention.last_sweep,
            },
            "storage": {
                **{name: place.as_dict() for name, place in hub.storage().items()},
                "required": hub.settings.require_mounts,
            },
            "ingest": {
                "partial": counts.get("partial", 0), "rejected": counts.get("rejected", 0),
                "stills_failed": int(hub.db.scalar("SELECT COUNT(*) FROM clips WHERE pipeline='failed'")),
            },
            "pipeline": {"queued": hub.pipeline.queued, "processed": hub.pipeline.processed,
                         "stages": [stage.name for stage in hub.pipeline.stages]},
            "detector": hub.detection.describe(),
            "alerts": hub.alerts.describe(),
            "blink": hub.blink.describe(),
            "push": hub.push.describe(),
            "devices": [hide_addresses(d, user) for d in hub.devices.list()],
            "config": {
                "version": hub.config.snapshot.version, "etag": hub.config.etag,
                "rejection": hub.config.rejection.as_dict() if hub.config.rejection else None,
            },
            "sockets": {"devices": hub.bus.count("device"), "web": hub.bus.count("web")},
            "live": hub.live.describe(),
        }
        if not addresses:
            del out["storage"]  # paths and mount sources (where /share and /data really are): family and up
        return out

    @app.get(f"{P}/health", response_model=HealthResponse, tags=["system"],
             summary="The health watch: every check with its level, one sentence and since when (every role)")
    async def health(user: User) -> HealthResponse:
        return HealthResponse(**hub.health.report())

    @app.post(f"{P}/retention/sweep", tags=["system"], summary="Run the retention sweep now (admin)")
    async def retention_sweep(user: Admin) -> dict[str, Any]:
        report = await asyncio.to_thread(hub.retention.sweep)
        note(by_age=report.get("by_age"), by_size=report.get("by_size"), freed_bytes=report.get("freed_bytes"))
        return report

    @app.get(f"{P}/audit", response_model=AuditPage, tags=["system"],
             summary="The audit log, newest first: sign-ins, role changes and every change made through this API (admin)")
    async def audit_list(
        user: Admin,
        who: Annotated[str | None, Query(alias="user", description="Only this sign-in name.")] = None,
        action: Annotated[str | None, Query(description="Only these actions, comma-separated (e.g. sign_in,config_patch).")] = None,
        from_: Annotated[str | None, Query(alias="from", description="From, inclusive: epoch seconds or ISO 8601.")] = None,
        to: Annotated[str | None, Query(description="To, exclusive.")] = None,
        before: Annotated[int | None, Query(ge=1, description="next from the previous page.")] = None,
        limit: Annotated[int, Query(ge=1, le=audit_store.PAGE_MAX)] = 100,
    ) -> AuditPage:
        rows = await asyncio.to_thread(
            hub.audit.list, user=who or None, action=action or None, since=_parse_time(from_, "from"),
            until=_parse_time(to, "to"), before_id=before, limit=limit + 1,
        )
        more = len(rows) > limit
        rows = rows[:limit]
        return AuditPage(
            rows=[AuditRow(**r, name=display_name(r["user"]) if r["user"] != "break-glass" else "Local admin (break-glass)") for r in rows],
            next=rows[-1]["id"] if more and rows else None,
            users=hub.audit.users(), actions=hub.audit.actions(), keep_days=audit_store.KEEP_DAYS,
        )

    # ---- alerts -------------------------------------------------------------------------------------

    def check_scope(scope: str) -> str:
        kind, _, name = scope.partition(":")
        if scope == "all":
            return scope
        if kind == "camera" and hub.config.doc.camera(name) is not None:
            return scope
        if kind == "rule" and any(r.id == name for r in hub.config.doc.system.alert_rules):
            return scope
        raise ApiError(422, "bad_scope", "scope is all, camera:<id> of a known camera, or rule:<id> of a known rule")

    @app.get(f"{P}/alerts", tags=["alerts"], summary="Alert records, newest first: fired or held back, with the reason and each target's delivery")
    async def alerts_list(
        user: User,
        limit: Annotated[int, Query(ge=1, le=200)] = 50,
        before: Annotated[int | None, Query(description="next from the previous page (an alert id).")] = None,
        camera: str | None = None,
        fired: bool | None = None,
        event: str | None = None,
    ) -> dict[str, Any]:
        rows = hub.alerts.list_alerts(limit=limit + 1, before_id=before, camera=camera, fired=fired, event=event)
        more = len(rows) > limit
        rows = rows[:limit]
        return {"alerts": rows, "next": rows[-1]["id"] if more and rows else None}

    @app.get(f"{P}/alerts/state", tags=["alerts"],
             summary="For the alert UI: the caller's unread counts, active snoozes, detector state, targets and the hourly cap")
    async def alerts_state(user: User) -> dict[str, Any]:
        now = time.time()
        doc = hub.config.doc
        names = set(hub.secrets.names())
        return {
            "unread": hub.events.unread_count(user.user, severity="alert"),
            "unread_events": hub.events.unread_count(user.user),
            "read_before": hub.events.read_before(user.user),
            "snoozes": with_names(sorted(hub.alerts.active_snoozes(now).values(), key=lambda s: s["scope"])),
            "detector": hub.detection.describe(),
            "targets": [{"name": t.name, "enabled": t.enabled, "secret_set": t.secret in names} for t in doc.system.alert_targets],
            "rate": hub.alerts.describe(now),
        }

    @app.post(f"{P}/alerts/snooze", tags=["alerts"], summary="Hold alerts back for a while: all, one camera or one rule (family and admin)")
    async def alerts_snooze(body: SnoozeBody, user: Family) -> dict[str, Any]:
        note(target=body.scope, minutes=body.minutes, until=body.until)
        scope = check_scope(body.scope)
        now = time.time()
        if (body.minutes is None) == (body.until is None):
            raise ApiError(422, "bad_snooze", "give minutes or until, not both")
        until = now + body.minutes * 60 if body.minutes is not None else float(body.until or 0)
        if until <= now:
            raise ApiError(422, "bad_snooze", "until is in the past")
        hub.alerts.snooze(scope, until, user.user)
        return {"snoozes": with_names(sorted(hub.alerts.active_snoozes(now).values(), key=lambda s: s["scope"]))}

    @app.delete(f"{P}/alerts/snooze/{{scope}}", status_code=204, tags=["alerts"], summary="End a snooze early (family and admin)")
    async def alerts_unsnooze(scope: str, user: Family) -> Response:
        if not hub.alerts.unsnooze(scope):
            raise ApiError(404, "no_snooze", "that scope is not snoozed")
        return Response(status_code=204)

    @app.post(f"{P}/alerts/targets/{{name}}/test", tags=["alerts"],
              summary="Send a sample alert to one target (admin). Always 200 with {ok, error}; the error never holds the address")
    async def alerts_target_test(name: str, user: Admin) -> dict[str, Any]:
        target = next((t for t in hub.config.doc.system.alert_targets if t.name == name), None)
        if target is None:
            raise ApiError(404, "no_target", "unknown alert target")
        if hub.secrets.get(target.secret) is None:
            raise ApiError(409, "secret_missing", f"store the secret '{target.secret}' first (PUT /secrets/{target.secret})")
        ok, error = await hub.notifier.send_text(
            name, "Test alert from Blink hub", f"This is a test sent by {user.label}. If you can read it, alerts to '{name}' work.",
        )
        note(ok=ok)
        hub.events.record_system("alert_test", f"{user.label} sent a test alert to '{name}': {'sent' if ok else 'failed'}", data={"target": name, "ok": ok, "error": error})
        return {"ok": ok, "error": error}

    # ---- displays -----------------------------------------------------------------------------------

    @app.get(f"{P}/devices", tags=["devices"], summary="Displays: online, last contact, versions, last heartbeat, health")
    async def devices(user: User) -> dict[str, Any]:
        return {"devices": [hide_addresses(d, user) for d in hub.devices.list()]}

    @app.post(f"{P}/devices", status_code=201, tags=["devices"], summary="Add a display (admin). The key is shown once, here")
    async def device_add(body: NewDevice, user: Admin) -> dict[str, Any]:
        try:
            key = hub.devices.create(body.id, body.name)
        except KeyError:
            raise ApiError(409, "device_exists", "a display with this id already has a key") from None
        except ValueError as exc:
            raise ApiError(422, "bad_device_id", str(exc)) from None
        return {"device": hub.devices.get(body.id), "key": key}

    @app.post(f"{P}/devices/{{device_id}}/key", tags=["devices"], summary="Give a display a new key (admin). The old key stops working at once")
    async def device_rotate(device_id: str, user: Admin) -> dict[str, Any]:
        try:
            return {"device": hub.devices.get(device_id), "key": hub.devices.rotate_key(device_id)}
        except KeyError:
            raise ApiError(404, "no_device", "unknown display") from None

    @app.delete(f"{P}/devices/{{device_id}}", status_code=204, tags=["devices"], summary="Remove a display and its key (admin)")
    async def device_delete(device_id: str, user: Admin) -> Response:
        if not hub.devices.delete(device_id):
            raise ApiError(404, "no_device", "unknown display")
        return Response(status_code=204)

    @app.post(f"{P}/devices/{{device_id}}/cmd", status_code=202, tags=["devices"],
              summary="Send a command to a connected display (admin): reboot, rescan, usb_reconnect, cleanup")
    async def device_cmd(device_id: str, body: DeviceCmd, user: Admin) -> dict[str, Any]:
        if hub.devices.get(device_id) is None:
            raise ApiError(404, "no_device", "unknown display")
        try:
            cmd_id = hub.devices.send_cmd(device_id, body.op)
        except LookupError:
            raise ApiError(409, "device_offline", "the display is not connected") from None
        note(op=body.op, cmd=cmd_id)
        hub.events.record_system("device_cmd", f"{user.label} sent '{body.op}' to display {device_id}", data={"device": device_id, "op": body.op, "id": cmd_id})
        return {"id": cmd_id, "op": body.op}

    @app.get(f"{P}/devices/{{device_id}}/log", tags=["devices"],
             summary="The display's journal as kept by the hub, newest first (Wi-Fi drops, USB resets, boots; family)")
    async def device_log(
        device_id: str, user: Family,
        limit: Annotated[int, Query(ge=1, le=2000)] = 200,
        before: Annotated[float | None, Query(description="Only lines older than this epoch time (paging)")] = None,
        level: Annotated[Literal["all", "warn", "error"], Query(description="warn = warnings and errors")] = "all",
    ) -> dict[str, Any]:
        if hub.devices.get(device_id) is None:
            raise ApiError(404, "no_device", "unknown display")
        lines = await asyncio.to_thread(hub.devices.log, device_id, limit, before, None if level == "all" else level)
        return {"device": device_id, "lines": lines}

    @app.get(f"{P}/devices/{{device_id}}/metrics", tags=["devices"],
             summary="Heartbeat figures (RSSI, drops, memory, amplifier, power save) for the last hours, oldest first")
    async def device_metrics(
        device_id: str, user: User, hours: Annotated[float, Query(gt=0, le=720)] = 24,
    ) -> dict[str, Any]:
        if hub.devices.get(device_id) is None:
            raise ApiError(404, "no_device", "unknown display")
        data = await asyncio.to_thread(hub.devices.metrics, device_id, time.time() - hours * 3600)
        return {"device": device_id, "hours": hours, **data}

    # ---- configuration ------------------------------------------------------------------------------

    def config_body() -> dict[str, Any]:
        snap = hub.config.snapshot
        return {
            "etag": snap.etag, "version": snap.version, "config": snap.data,
            "rejection": hub.config.rejection.as_dict() if hub.config.rejection else None,
        }

    @app.get(f"{P}/config", tags=["config"], summary="The whole configuration document with its ETag (admin)",
             responses={304: {"description": "Not modified"}})
    async def config_get(user: Admin, if_none_match: Annotated[str | None, Header()] = None) -> Response:
        etag = hub.config.etag
        if etag_listed(if_none_match, etag):
            return Response(status_code=304, headers={"ETag": quote_etag(etag)})
        return JSONResponse(config_body(), headers={"ETag": quote_etag(etag), "Cache-Control": "no-cache"})

    @app.patch(f"{P}/config", tags=["config"],
               summary="Change the configuration (admin): JSON merge patch (RFC 7396) with If-Match. 412 on conflict, 422 when invalid")
    async def config_patch(request: Request, user: Admin, if_match: Annotated[str | None, Header()] = None) -> Response:
        expected = single_etag(if_match)
        if expected is None:
            raise ApiError(428, "if_match_required", "send If-Match with the ETag the change is based on")
        try:
            patch = await request.json()
        except ValueError:
            raise ApiError(400, "bad_json", "the body is not JSON") from None
        note(sections=changed_sections(patch), base=expected)
        try:
            hub.config.patch(patch, if_match=expected, actor=user.user)
        except ConfigConflict as exc:
            raise ApiError(412, "etag_mismatch", "the configuration changed; fetch it again",
                           headers={"ETag": quote_etag(exc.current_etag)}, etag=exc.current_etag) from None
        except ConfigInvalid as exc:
            raise ApiError(422, "invalid_config", str(exc), errors=exc.errors) from None
        return JSONResponse(config_body(), headers={"ETag": quote_etag(hub.config.etag)})

    @app.get(f"{P}/config/schema", tags=["config"], summary="JSON Schema of the configuration document, for generated forms")
    async def config_schema(user: User) -> dict[str, Any]:
        return ConfigDoc.model_json_schema()

    @app.get(f"{P}/config/history", tags=["config"], summary="Saved versions, newest first (admin)")
    async def config_history(user: Admin) -> dict[str, Any]:
        return {"versions": hub.config.history()}

    @app.get(f"{P}/config/history/{{version}}", tags=["config"], summary="One saved version (admin)")
    async def config_history_get(version: int, user: Admin) -> dict[str, Any]:
        try:
            return {"version": version, "config": hub.config.history_doc(version)}
        except KeyError:
            raise ApiError(404, "no_version", "that version is not kept") from None

    @app.post(f"{P}/config/rollback/{{version}}", tags=["config"], summary="Make a saved version current again, as a new version (admin)")
    async def config_rollback(version: int, user: Admin) -> Response:
        note(version=version)
        try:
            hub.config.rollback(version, actor=user.user)
        except KeyError:
            raise ApiError(404, "no_version", "that version is not kept") from None
        except ConfigInvalid as exc:
            raise ApiError(422, "invalid_config", str(exc), errors=exc.errors) from None
        return JSONResponse(config_body(), headers={"ETag": quote_etag(hub.config.etag)})

    # ---- secrets (names only are ever returned) -----------------------------------------------------

    @app.get(f"{P}/secrets", tags=["config"], summary="Names of the stored secrets and which alert targets lack one (admin)")
    async def secrets_list(user: Admin) -> dict[str, Any]:
        names = hub.secrets.names()
        wanted = [t.secret for t in hub.config.doc.system.alert_targets]
        return {"names": names, "missing": sorted(set(wanted) - set(names))}

    @app.put(f"{P}/secrets/{{name}}", status_code=204, tags=["config"], summary="Store a secret, e.g. an Apprise address (admin). It is never returned")
    async def secret_put(name: Annotated[str, FastApiPath(pattern=r"^[A-Za-z0-9_.-]{1,64}$")], body: SecretValue, user: Admin) -> Response:
        hub.secrets.set(name, body.value)  # the audit row holds the name (the path) only, never the value
        hub.events.record_system("secret_set", f"{user.label} stored the secret '{name}'", data={"name": name})
        return Response(status_code=204)

    @app.delete(f"{P}/secrets/{{name}}", status_code=204, tags=["config"], summary="Delete a secret (admin)")
    async def secret_delete(name: str, user: Admin) -> Response:
        if not hub.secrets.delete(name):
            raise ApiError(404, "no_secret", "no secret with that name")
        return Response(status_code=204)

    # ---- Blink --------------------------------------------------------------------------------------

    @app.get(f"{P}/blink", tags=["blink"], summary="Blink login state: ok, needs_login, unreachable or not_configured")
    async def blink_state(user: User) -> dict[str, Any]:
        return hub.blink.describe()

    def blink_error(exc: BlinkUnavailable) -> Response:
        """503 while Blink cannot serve; 429 for the sign-in brake; 400 for a wrong paste or PIN."""
        status = {"too_many_attempts": 429}.get(exc.reason)
        if status is None:
            status = 503 if exc.reason in ("blink_not_configured", "unreachable", "not_started", "needs_login") else 400
        return error_response(status, exc.reason, str(exc), blink=hub.blink.state)

    @app.post(f"{P}/blink/login/start", tags=["blink"], summary="Begin the Blink sign-in (admin). 503 while no Blink client is configured, 429 after too many tries")
    async def blink_login_start(user: Admin) -> Response:
        try:
            return JSONResponse(await hub.blink.login_start())
        except BlinkUnavailable as exc:
            return blink_error(exc)

    @app.post(f"{P}/blink/login/complete", tags=["blink"], summary="Finish the Blink sign-in with the address the hosted page redirected to (admin). The answer says whether Blink wants a PIN")
    async def blink_login_complete(body: LoginComplete, user: Admin) -> Response:
        try:
            await hub.blink.login_complete(body.callback_url)
        except BlinkUnavailable as exc:
            return blink_error(exc)
        return JSONResponse(hub.blink.describe())

    @app.post(f"{P}/blink/pin/send", tags=["blink"], summary="Ask Blink to send the PIN it wants after a sign-in (admin)")
    async def blink_pin_send(user: Admin) -> Response:
        try:
            await hub.blink.verification_send()
        except BlinkUnavailable as exc:
            return blink_error(exc)
        return JSONResponse(hub.blink.describe())

    @app.post(f"{P}/blink/pin", tags=["blink"], summary="Give Blink the PIN it sent (admin)")
    async def blink_pin(body: PinBody, user: Admin) -> Response:
        try:
            await hub.blink.verification_submit(body.pin)
        except BlinkUnavailable as exc:
            return blink_error(exc)
        return JSONResponse(hub.blink.describe())

    @app.post(f"{P}/blink/logout", tags=["blink"], summary="Forget the Blink session on this hub (admin)")
    async def blink_logout(user: Admin) -> Response:
        try:
            await hub.blink.logout()
        except BlinkUnavailable as exc:
            return blink_error(exc)
        return JSONResponse(hub.blink.describe())

    @app.post(f"{P}/blink/refresh", tags=["blink"], summary="Read Blink's camera list and status now (admin)")
    async def blink_refresh(user: Admin) -> Response:
        hub.blink.poke()
        return JSONResponse(hub.blink.describe(), status_code=202)

    # ---- live view (M3) -----------------------------------------------------------------------------

    def live_json(session, user: WebUser) -> dict[str, Any]:
        return session.snapshot() | {"camera_name": session.camera_name, "cap_s": int(session.cap_s),
                                     "ts_ws": f"{P}/live/{session.sid}/ts",
                                     "talk": bool(hub.blink.caps.get("talk")) and user.at_least("family"),
                                     "talk_ws": f"{P}/live/{session.sid}/talk"}

    @app.post(f"{P}/live", status_code=201, tags=["live"],
              summary="Start or join a camera's live view (any role); then open ts_ws within 10 s. Refusals carry retry_after_s where waiting helps")
    async def live_start(body: LiveOpen, user: User) -> Response:
        note(target=body.camera)
        try:
            session = await hub.live.open(body.camera)
        except LiveRefused as exc:
            extra = {"retry_after_s": exc.retry_after_s} if exc.retry_after_s is not None else {}
            note(refused=exc.reason)
            return error_response(exc.status, exc.reason, exc.detail, **extra)
        note(sid=session.sid)
        return JSONResponse(live_json(session, user), status_code=201)

    @app.get(f"{P}/live/{{sid}}", tags=["live"], summary="A live session's state (also pushed as `live` messages on /ws)")
    async def live_state(sid: str, user: User) -> dict[str, Any]:
        session = hub.live.session(sid)
        if session is None:
            raise ApiError(404, "no_live", "no such live session")
        return live_json(session, user)

    @app.delete(f"{P}/live/{{sid}}", status_code=204, tags=["live"], summary="Stop watching; the session ends at once unless someone else watches")
    async def live_stop(sid: str, user: User) -> Response:
        hub.live.end(sid, user.user)
        return Response(status_code=204)

    @app.websocket(f"{P}/live/{{sid}}/ts")
    async def live_ts(ws: WebSocket, sid: str, user: User) -> None:
        session = hub.live.session(sid)
        if session is None:
            await ws.close(code=1008, reason="no_live")
            return
        await serve_browser(ws, session, user.user)

    @app.websocket(f"{P}/live/{{sid}}/talk")
    async def live_talk(ws: WebSocket, sid: str, user: Talker) -> None:
        session = hub.live.session(sid)
        if session is None:
            await ws.close(code=1008, reason="no_live")
            return
        note(camera=session.camera_id)
        await serve_talk(ws, session, user.user)

    # ---- live updates -------------------------------------------------------------------------------

    @app.websocket(f"{P}/ws")
    async def web_ws(ws: WebSocket, user: User) -> None:
        await ws.accept()
        sub = hub.bus.subscribe("web")
        try:
            await run_socket(ws, hub, sub, on_text=lambda text: None, silence_timeout=None)
        finally:
            hub.bus.unsubscribe(sub)

    # ---- phone notifications (api_push.py) ----------------------------------------------------------

    add_push_routes(app, hub)

    # ---- the web app's files ------------------------------------------------------------------------

    dist = Path(hub.settings.web_dist).resolve() if hub.settings.web_dist else None
    if dist is not None and (dist / "index.html").is_file():

        @app.get("/{full_path:path}", include_in_schema=False)
        async def spa(full_path: str, user: User) -> Response:
            if full_path.startswith("api/"):
                raise ApiError(404, "not_found", "no such API route")
            candidate = (dist / full_path).resolve()
            if full_path and candidate.is_file() and dist in candidate.parents:
                special = APP_FILES.get(full_path)
                if special is not None:  # the installable app's manifest and service worker (webapp/README.md)
                    media_type, headers = special
                    return FileResponse(candidate, media_type=media_type, headers=headers)
                return FileResponse(candidate)
            return FileResponse(dist / "index.html", headers={"Cache-Control": "no-cache"})

    elif hub.settings.web_dist:
        log.warning("BLINK_HUB_WEB_DIST=%s has no index.html; serving the API only", hub.settings.web_dist)

    check_routes(app, OPEN_PATHS)  # a route without a declared minimum role stops the hub here (access.py)
    return app
