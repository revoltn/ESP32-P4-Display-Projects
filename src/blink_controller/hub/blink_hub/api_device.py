"""The device listener: what a display talks to (technical approach, section 4).

Base path ``/api/v1``. Every request and the WebSocket upgrade carry ``X-Device-Id`` and
``X-Api-Key``. Plain HTTP on the LAN (NFR-SEC-01). No web routes are served here, and a request
carrying any ``Remote-*`` header is refused.

``contract/device-hub.openapi.yaml`` is generated from this file.
"""

from __future__ import annotations

import json
import logging
import re
import time
from typing import Annotated, Any, Literal

from fastapi import Depends, FastAPI, Header, Query, Request
from fastapi.exceptions import RequestValidationError
from fastapi.openapi.utils import get_openapi
from fastapi.responses import FileResponse, JSONResponse, Response
from pydantic import BaseModel, ConfigDict, Field, TypeAdapter, ValidationError
from starlette.websockets import WebSocket

from . import API_PREFIX, __version__, messages, tzrule
from .api_common import (
    ApiError, api_error_handler, camera_list, error_response, etag_listed, quote_etag, run_socket, single_etag,
    still_response, validation_handler,
)
from .auth import has_identity_headers
from .config import ConfigConflict, ConfigInvalid
from .config_models import CameraCfg, CardCfg, EspDeviceCfg, LiveCfg, SnapshotsCfg
from .events import iso_utc
from .hub import Hub
from .ingest import MAX_QUERY_BATCH
from .live import LiveRefused, VideoSpec, serve_display_audio, serve_display_video

log = logging.getLogger(__name__)

# The parts of ``system`` a display may read and change (FR-OPT-03).
DEVICE_SYSTEM_KEYS = ("timezone", "cameras", "snapshots", "live", "card", "push_events")
_FIRMWARE_VERSION = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$")
_device_message = TypeAdapter(messages.DeviceToHub)


# ---- request and response bodies --------------------------------------------------------------------


class RegisterRequest(BaseModel):
    model_config = ConfigDict(extra="allow")

    firmware: str = Field(default="", max_length=64, description="Firmware version.")
    hardware: str = Field(default="", max_length=64, description="Board name and revision.")
    capabilities: dict[str, Any] = Field(default={}, description="What this firmware can do, e.g. {\"live\": true, \"talk\": false, \"rot\": 90}.")
    reset_reason: str = Field(default="", max_length=64, description="Why the display last started (power_on, panic, ota, ...).")


class HubCaps(BaseModel):
    snapshot: bool
    live: bool
    talk: bool
    arm: bool


class LiveVideoRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    w: int = Field(default=800, ge=16, le=1920, multiple_of=16, description="Width of every frame on the wire (panel columns).")
    h: int = Field(default=1120, ge=16, le=1920, multiple_of=16, description="Height of every frame on the wire (panel rows).")
    rot: Literal[0, 90, 180, 270] = Field(default=90, description="Degrees the hub turns the picture counter-clockwise, as for stills.")
    fit: Literal["contain", "cover"] = "contain"
    fps_max: int = Field(default=15, ge=1, le=15)
    q: int = Field(default=60, ge=30, le=90, description="JPEG quality.")


class LiveAudioRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    rate: Literal[16000] = 16000


class LiveRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")

    camera: str = Field(max_length=64, description="A camera id from GET /cameras.")
    video: LiveVideoRequest = LiveVideoRequest()
    audio: LiveAudioRequest | None = Field(default=None, description="Omit for no sound.")


class LiveStarted(BaseModel):
    sid: str
    camera: str
    state: Literal["starting", "streaming"]
    cap_s: int = Field(description="The session ends this many seconds after Blink's relay connects (B24).")
    video_ws: str = Field(description="Open within 10 s: JPEG frames and state messages.")
    audio_ws: str | None = Field(description="Open within 10 s: 20 ms PCM frames. Null when no audio was asked for.")


class RegisterResponse(BaseModel):
    server_time: int = Field(description="Hub time, epoch seconds (UTC).")
    server_time_iso: str
    timezone: str
    tz_posix: str = Field(description="POSIX TZ rule for the configured zone, for setenv(\"TZ\").")
    config_etag: str
    events_url: str = Field(description="Path of the events WebSocket.")
    caps: HubCaps
    hub_version: str
    device_id: str
    heartbeat_s: int = 30


class ClipRef(BaseModel):
    path: str = Field(min_length=1, max_length=255, description="Path on the card, forward slashes, e.g. blink/26-11/26-11-20/04-38-40_garage_001.mp4.")
    size: int = Field(ge=0)


class ClipQuery(BaseModel):
    volume: str = Field(pattern=r"^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$", description="The card's volume serial.")
    clips: list[ClipRef] = Field(max_length=MAX_QUERY_BATCH)


class PartialClip(BaseModel):
    path: str
    offset: int = Field(description="Bytes the hub already holds; resume the PUT from here.")


class RejectedClip(BaseModel):
    path: str
    reason: str = Field(description="Why the hub will not take this file: layout, in_progress, not_playable, backup_folder_off, ...")


class ClipQueryResponse(BaseModel):
    """Anything not listed is held by the hub and needs no upload."""

    missing: list[str]
    partial: list[PartialClip]
    rejected: list[RejectedClip] = Field(description="Do not upload these; count them as failed.")


class UploadResult(BaseModel):
    model_config = ConfigDict(extra="allow")

    status: Literal["created", "held", "replaced", "partial"] | None = None
    event: str | None = None
    camera: str | None = None
    path: str | None = Field(default=None, description="Where the clip was filed, relative to the share.")
    offset: int | None = None
    duplicate: bool | None = None
    error: str | None = None
    detail: str | None = None
    attempts: int | None = None
    final: bool | None = Field(default=None, description="True on a 422 when sending the same file again cannot help.")


class DeviceSystemView(BaseModel):
    timezone: str
    tz_posix: str = Field(description="Read-only: derived from timezone by the hub.")
    cameras: list[CameraCfg]
    snapshots: SnapshotsCfg
    live: LiveCfg
    card: CardCfg
    push_events: bool


class DeviceConfigResponse(BaseModel):
    etag: str
    version: int
    system: DeviceSystemView
    device: EspDeviceCfg


class DeviceConfigPatch(BaseModel):
    """A JSON merge patch (RFC 7396) over the document ``GET /device/config`` returns."""

    model_config = ConfigDict(extra="forbid")

    system: dict[str, Any] | None = None
    device: dict[str, Any] | None = None


class LastAlert(BaseModel):
    event: str
    ts: int = Field(description="The event's time, epoch seconds.")
    label: str | None = Field(description="person, vehicle or animal; null for a rule that matches any movement.")
    title: str


class CameraHighlights(BaseModel):
    bell_s: int = Field(description="Doorbell press highlight, seconds; 0 = off (always 0 for a camera that is not a doorbell).")
    mov_s: int = Field(description="Immediate-movement (push) highlight, seconds; 0 = off.")
    clip_s: int = Field(description="Fresh-clip highlight, seconds; 0 = off.")


class DeviceCamera(BaseModel):
    id: str
    name: str
    type: Literal["camera", "doorbell"]
    order: int
    visible: bool
    online: bool | None = Field(description="From Blink; null when unknown.")
    battery: str | None = Field(description="From Blink (ok, low); null when unknown.")
    last_motion: int | None = Field(description="Start of the newest clip, epoch seconds.")
    still_etag: str | None
    still_ts: int | None = Field(description="When the latest still was taken, epoch seconds.")
    still_source: Literal["clip", "snapshot"] | None
    last_alert: LastAlert | None = Field(description="The camera's newest alert of the last 24 hours, for the tile highlight; null if none.")
    armed: bool | None = Field(description="Blink's armed state for the camera's system; null when unknown.")
    hl: CameraHighlights | None = Field(default=None, description="The camera's tile-highlight settings (Settings, Cameras); older hubs omit it.")


class CamerasResponse(BaseModel):
    cameras: list[DeviceCamera]
    blink: messages.BlinkState


class ErrorBody(BaseModel):
    model_config = ConfigDict(extra="allow")

    error: str
    detail: str | None = None


_ERR = {"model": ErrorBody}


def device_config_view(hub: Hub, device_id: str) -> DeviceConfigResponse:
    snap = hub.config.snapshot
    system = snap.doc.system
    return DeviceConfigResponse(
        etag=snap.etag,
        version=snap.version,
        system=DeviceSystemView(
            timezone=system.timezone,
            tz_posix=tzrule.posix_tz(system.timezone),
            cameras=snap.doc.cameras_sorted(),
            snapshots=system.snapshots,
            live=system.live,
            card=system.card,
            push_events=system.push_events,
        ),
        device=snap.doc.esp_devices.get(device_id) or EspDeviceCfg(name=device_id),
    )


def device(request: Request) -> str:
    """Authenticate a display. Returns its id."""
    hub: Hub = request.app.state.hub
    if has_identity_headers(request.headers.keys()):
        raise ApiError(403, "identity_headers_refused", "Remote-* headers are not accepted on the device listener")
    device_id = request.headers.get("x-device-id")
    if not hub.devices.authenticate(device_id, request.headers.get("x-api-key")):
        raise ApiError(401, "bad_device_key", "unknown device or wrong key")
    assert device_id is not None
    hub.devices.touch(device_id, request.client.host if request.client else None)
    return device_id


Device = Annotated[str, Depends(device)]


DEVICE_WS = {
    f"{API_PREFIX}/device/ws": {
        "description": (
            "Events and the heartbeat. The upgrade carries X-Device-Id and X-Api-Key like every "
            "request; a wrong key or any Remote-* header closes it with 1008 before it is accepted. "
            "JSON text frames both ways. The hub's first message is always `hello` (wait at most "
            "10 s); it sends `ping` after 30 s of quiet. The display sends `status` every 30 s; the "
            "hub closes a socket that has been silent for 120 s. Reconnect with back-off 1, 2, 5, "
            "10, 30 s (technical approach 4.4)."
        ),
        "client_to_server": {"$ref": "ws-messages.schema.json#/$defs/DeviceToHub"},
        "server_to_client": {"$ref": "ws-messages.schema.json#/$defs/HubToDevice"},
    },
    f"{API_PREFIX}/live/{{sid}}/video": {
        "description": (
            "One display's live picture (technical approach 3.8, 4.1-4.3). Open within 10 s of POST /live, "
            "with X-Device-Id and X-Api-Key. Hub -> display: a text `live` message (LiveMsg) at once, on "
            "every change and every 5 s; binary frames = 16-byte little-endian header "
            "('B','J', ver u8 = 1, flags u8 = 0, seq u32, pts_ms u32, w u16, h u16) + a baseline 4:2:0 JPEG of "
            "exactly w x h, already turned, at most 256 KB. Display -> hub: {\"ack\":seq,\"dec_ms\":n} for every "
            "frame (optionally \"drop\":1 or \"err\":\"...\"); at most two frames are unacknowledged and the "
            "newest replaces a waiting one, so `seq` counts every frame made and a gap means frames were "
            "replaced (the link is slower than the picture); 10 s without an ack drops the display. Optional "
            "{\"t\":\"set\",\"q\":30-90,\"fps\":1-15} changes quality and rate. After `ended` or `error` the hub "
            "closes with 1000. Closing this socket leaves the session; no automatic reconnect (B33)."
        ),
        "client_to_server": None,
        "server_to_client": {"$ref": "ws-messages.schema.json#/$defs/LiveMsg"},
    },
    f"{API_PREFIX}/live/{{sid}}/audio": {
        "description": (
            "One display's live sound (3.9). Hub -> display only: binary frames = 4-byte little-endian header "
            "(type u8 = 1 PCM, flags u8 = 0, seq u16) + 640 bytes = 20 ms of 16 kHz mono signed 16-bit PCM. "
            "Older frames are dropped beyond 200 ms. A stream without sound closes this socket early; the "
            "picture is unaffected."
        ),
        "client_to_server": None,
        "server_to_client": None,
    },
}


def _device_openapi(app: FastAPI) -> dict[str, Any]:
    """The OpenAPI document as the contract needs it.

    FastAPI documents a request-validation failure as 422; on this listener that is answered 400,
    because 422 means "the clip failed a check, send it again". The key headers are declared as
    one security requirement (both together), and the events socket as ``x-websockets``.
    """
    if app.openapi_schema:
        return app.openapi_schema
    schema = get_openapi(title=app.title, version=app.version, description=app.description, routes=app.routes)
    bad_request = {
        "description": "Malformed request: a header, parameter or body is missing or wrong",
        "content": {"application/json": {"schema": {"$ref": "#/components/schemas/ErrorBody"}}},
    }
    for item in schema.get("paths", {}).values():
        for operation in item.values():
            responses = operation.setdefault("responses", {})
            default_422 = responses.get("422")
            if default_422 is not None and "HTTPValidationError" in json.dumps(default_422):
                del responses["422"]
            responses.setdefault("400", bad_request)
    components = schema.setdefault("components", {})
    for name in ("HTTPValidationError", "ValidationError"):
        components.get("schemas", {}).pop(name, None)
    components["securitySchemes"] = {
        "deviceId": {"type": "apiKey", "in": "header", "name": "X-Device-Id", "description": "The display's id, e.g. display-1."},
        "deviceKey": {"type": "apiKey", "in": "header", "name": "X-Api-Key", "description": "The display's own key, compared in constant time."},
    }
    schema["security"] = [{"deviceId": [], "deviceKey": []}]
    schema["x-websockets"] = DEVICE_WS
    app.openapi_schema = schema
    return schema


def create_device_app(hub: Hub) -> FastAPI:
    app = FastAPI(
        title="blink-hub device API",
        version=__version__,
        description=(
            "What a display calls. Every request and the WebSocket upgrade carry `X-Device-Id` and "
            "`X-Api-Key`; requests carrying any `Remote-*` header are refused.\n\n"
            "Events and the heartbeat use `WS /api/v1/device/ws` (JSON text frames). OpenAPI has no "
            "words for a WebSocket, so it is described under `x-websockets` and its messages in "
            "`ws-messages.schema.json`.\n\n"
            "Upload status codes: 201 filed, 200 already held, 202/408/409 continue from "
            "`Upload-Offset`, 422 the clip failed a check (send it again from 0 unless `final`), "
            "503/507 try later, 400 malformed (never retried as is).\n\n"
            "Live view: `POST /live` starts or joins a camera's session, then the display opens the two "
            "sockets in `x-websockets` within 10 s; `DELETE /live/{sid}` stops it. Refusals carry "
            "`retry_after_s` where waiting helps; a display never retries on its own (B33)."
        ),
        docs_url=None, redoc_url=None, openapi_url=None,
    )
    app.add_exception_handler(ApiError, api_error_handler)
    # A malformed request is 400 here, never 422: on this listener 422 means "the clip failed a
    # check, send it again", and a display must not confuse the two.
    app.add_exception_handler(RequestValidationError, validation_handler(400))
    app.state.hub = hub
    app.openapi = lambda: _device_openapi(app)  # type: ignore[method-assign]

    auth_errors: dict[int | str, dict[str, Any]] = {401: _ERR, 403: _ERR}

    @app.get("/healthz", include_in_schema=False)
    async def healthz() -> dict[str, Any]:
        return {"ok": True, "version": __version__}

    # ---- registration and configuration -----------------------------------------------------------

    @app.post(f"{API_PREFIX}/device/register", response_model=RegisterResponse, responses=auth_errors, tags=["device"],
              summary="Announce a start: firmware, hardware, capabilities, reset reason")
    async def register(body: RegisterRequest, request: Request, device_id: Device) -> RegisterResponse:
        hub.devices.register(device_id, body.model_dump(), request.client.host if request.client else None)
        now = time.time()
        zone = hub.config.doc.system.timezone
        caps = hub.blink.caps
        return RegisterResponse(
            server_time=int(now),
            server_time_iso=iso_utc(now) or "",
            timezone=zone,
            tz_posix=tzrule.posix_tz(zone),
            config_etag=hub.config.etag,
            events_url=f"{API_PREFIX}/device/ws",
            caps=HubCaps(snapshot=caps.get("snapshot", False), live=caps.get("live", False),
                         talk=caps.get("talk", False), arm=caps.get("arm", False)),
            hub_version=__version__,
            device_id=device_id,
        )

    @app.get(f"{API_PREFIX}/device/config", response_model=DeviceConfigResponse, tags=["device"],
             responses={304: {"description": "Not modified (If-None-Match named the current ETag)"}, **auth_errors},
             summary="The system values a display needs plus its own esp_devices entry")
    async def get_config(device_id: Device, if_none_match: Annotated[str | None, Header()] = None) -> Response:
        etag = hub.config.etag
        headers = {"ETag": quote_etag(etag)}
        if etag_listed(if_none_match, etag):
            return Response(status_code=304, headers=headers)
        return JSONResponse(device_config_view(hub, device_id).model_dump(mode="json"), headers=headers)

    @app.patch(f"{API_PREFIX}/device/config", response_model=DeviceConfigResponse, tags=["device"],
               responses={412: _ERR, 422: _ERR, 428: _ERR, **auth_errors},
               summary="Change shared settings from the display: JSON merge patch with If-Match")
    async def patch_config(body: DeviceConfigPatch, device_id: Device, if_match: Annotated[str | None, Header()] = None) -> Response:
        expected = single_etag(if_match)
        if expected is None:
            raise ApiError(428, "if_match_required", "send If-Match with the ETag the change is based on")
        patch: dict[str, Any] = {}
        if body.system is not None:
            unknown = sorted(set(body.system) - set(DEVICE_SYSTEM_KEYS))
            if unknown:
                raise ApiError(422, "not_editable", f"a display may not change system.{unknown[0]}", fields=unknown)
            patch["system"] = body.system
        if body.device is not None:
            patch["esp_devices"] = {device_id: body.device}
        try:
            hub.config.patch(patch, if_match=expected, actor=f"display {device_id}")
        except ConfigConflict as exc:
            raise ApiError(412, "etag_mismatch", "the configuration changed; fetch it again", headers={"ETag": quote_etag(exc.current_etag)}, etag=exc.current_etag) from None
        except ConfigInvalid as exc:
            raise ApiError(422, "invalid_config", str(exc), errors=exc.errors) from None
        return JSONResponse(device_config_view(hub, device_id).model_dump(mode="json"), headers={"ETag": quote_etag(hub.config.etag)})

    # ---- clips ------------------------------------------------------------------------------------

    @app.post(f"{API_PREFIX}/clips/query", response_model=ClipQueryResponse, responses=auth_errors, tags=["clips"],
              summary="Which of these clips does the hub still need?")
    async def clips_query(body: ClipQuery, device_id: Device) -> dict[str, Any]:
        return hub.ingest.query(body.volume, [(c.path, c.size) for c in body.clips])

    @app.head(f"{API_PREFIX}/clips/{{path:path}}", tags=["clips"], summary="Upload state of one clip",
              responses={200: {"description": "Known. Headers: Upload-Offset, Upload-Length, X-Complete (1 or 0)"},
                         404: {"description": "Never seen"}, **auth_errors})
    async def clip_head(
        path: str, device_id: Device,
        x_volume: Annotated[str, Header(description="The card's volume serial.")],
        upload_length: Annotated[int | None, Header(description="The clip's size, to pick the right upload when a path was seen at two sizes.")] = None,
    ) -> Response:
        state = hub.ingest.state(x_volume, path, upload_length)
        if state is None:
            return Response(status_code=404)
        return Response(status_code=200, headers={
            "Upload-Offset": str(state.offset), "Upload-Length": str(state.length), "X-Complete": "1" if state.complete else "0",
        })

    @app.put(
        f"{API_PREFIX}/clips/{{path:path}}", tags=["clips"], response_model=UploadResult,
        summary="Upload a clip, or the rest of one: the body is bytes `offset` to the end",
        responses={
            200: {"model": UploadResult, "description": "Already held (or an identical copy is)"},
            201: {"model": UploadResult, "description": "Checked and filed"},
            202: {"model": UploadResult, "description": "Body ended before Upload-Length; continue from Upload-Offset"},
            400: _ERR,
            408: {"model": UploadResult, "description": "No data for 60 s; resume from Upload-Offset"},
            409: {"model": UploadResult, "description": "Wrong offset. The hub's offset is in Upload-Offset and the body"},
            413: _ERR,
            422: {"model": UploadResult, "description": "The complete clip failed a check (crc_mismatch, not_playable). Queue it again and send from 0"},
            503: {"model": UploadResult, "description": "The hub cannot check clips right now; the bytes are kept, retry later"},
            507: _ERR,
            **auth_errors,
        },
        openapi_extra={"requestBody": {"required": True, "content": {"video/mp4": {"schema": {"type": "string", "format": "binary"}}}}},
    )
    async def clip_put(
        path: str, request: Request, device_id: Device,
        upload_length: Annotated[int, Header(description="Total size of the clip in bytes.")],
        x_clip_crc32: Annotated[str, Header(description="CRC-32 (zlib / IEEE 802.3) of the whole clip, 8 hex digits.")],
        x_volume: Annotated[str, Header(description="The card's volume serial.")],
        offset: Annotated[int, Query(ge=0, description="Position of the first body byte within the clip.")] = 0,
    ) -> Response:
        result = await hub.ingest.receive(
            device_id=device_id, volume=x_volume, path=path, size=upload_length, crc32=x_clip_crc32,
            offset=offset, stream=request.stream(),
        )
        return JSONResponse(result.body, status_code=result.status, headers=result.headers)

    # ---- cameras and stills -----------------------------------------------------------------------

    @app.get(f"{API_PREFIX}/cameras", response_model=CamerasResponse, responses=auth_errors, tags=["cameras"],
             summary="Cameras in display order, with status and the latest still's ETag")
    async def cameras(device_id: Device) -> dict[str, Any]:
        return {"cameras": camera_list(hub, for_web=False), "blink": hub.blink.state}

    @app.get(
        f"{API_PREFIX}/cameras/{{camera_id}}/still", tags=["cameras"],
        summary="The camera's latest still as a baseline 4:2:0 JPEG at the size asked for",
        responses={200: {"content": {"image/jpeg": {}}, "description": "JPEG with ETag, X-Still-Time and X-Still-Source"},
                   304: {"description": "Not modified"}, 404: _ERR, **auth_errors},
    )
    async def camera_still(
        camera_id: str, request: Request, device_id: Device,
        w: Annotated[int, Query(ge=16, le=4096, description="Width of the delivered JPEG.")] = 640,
        h: Annotated[int, Query(ge=16, le=4096, description="Height of the delivered JPEG.")] = 360,
        fit: Annotated[Literal["cover", "contain"], Query(description="cover crops to fill; contain letterboxes.")] = "cover",
        rot: Annotated[int, Query(json_schema_extra={"enum": [0, 90, 180, 270]}, description="Degrees the hub turns the picture counter-clockwise. With 90 or 270 the picture is fitted into h x w first, so the result is still w x h.")] = 0,
        q: Annotated[int, Query(ge=20, le=95, description="JPEG quality.")] = 80,
    ) -> Response:
        if rot not in (0, 90, 180, 270):
            raise ApiError(400, "bad_request", "rot must be 0, 90, 180 or 270")
        if hub.config.doc.camera(camera_id) is None:
            raise ApiError(404, "no_camera", "unknown camera")
        return await still_response(hub, request, hub.media.latest_still(camera_id), width=w, height=h, fit=fit, rot=rot, quality=q, fmt="jpeg")

    @app.post(f"{API_PREFIX}/cameras/{{camera_id}}/still/refresh", status_code=202, tags=["cameras"],
              summary="Ask Blink for a fresh snapshot (wakes the camera; rate-limited by the hub)",
              responses={202: {"description": "Requested; a `still` event follows"}, 404: _ERR, 503: _ERR, **auth_errors})
    async def camera_refresh(camera_id: str, device_id: Device) -> Response:
        return await request_snapshot(hub, camera_id)

    @app.get(
        f"{API_PREFIX}/events/{{event_id}}/still", tags=["cameras"],
        summary="An event's own picture (the detector's best frame) as a baseline 4:2:0 JPEG, for the alert banner",
        responses={200: {"content": {"image/jpeg": {}}, "description": "JPEG with ETag (the still's) and X-Still-Id"},
                   304: {"description": "Not modified"}, 404: _ERR, **auth_errors},
    )
    async def event_still(
        event_id: str, request: Request, device_id: Device,
        w: Annotated[int, Query(ge=16, le=4096, description="Width of the delivered JPEG.")] = 320,
        h: Annotated[int, Query(ge=16, le=4096, description="Height of the delivered JPEG.")] = 180,
        fit: Annotated[Literal["cover", "contain"], Query(description="cover crops to fill; contain letterboxes.")] = "cover",
        rot: Annotated[int, Query(json_schema_extra={"enum": [0, 90, 180, 270]}, description="Degrees the hub turns the picture counter-clockwise, as for the camera still.")] = 0,
        q: Annotated[int, Query(ge=20, le=95, description="JPEG quality.")] = 80,
    ) -> Response:
        if rot not in (0, 90, 180, 270):
            raise ApiError(400, "bad_request", "rot must be 0, 90, 180 or 270")
        still = hub.media.event_still(event_id)
        if still is None:
            raise ApiError(404, "no_still", "this event has no picture (unknown event, or its clip was removed)")
        return await still_response(hub, request, still, width=w, height=h, fit=fit, rot=rot, quality=q, fmt="jpeg",
                                    cache_control="private, max-age=3600")

    # ---- firmware ---------------------------------------------------------------------------------

    @app.get(f"{API_PREFIX}/device/firmware/{{name}}", tags=["device"],
             summary="A firmware image announced by an `ota` event: {version}.bin",
             responses={200: {"content": {"application/octet-stream": {}}}, 404: _ERR, **auth_errors})
    async def firmware(name: str, device_id: Device) -> Response:
        version = name[:-4] if name.endswith(".bin") else ""
        if not _FIRMWARE_VERSION.match(version):
            raise ApiError(404, "no_firmware", "expected {version}.bin")
        path = hub.settings.firmware_dir / f"{version}.bin"
        if not path.is_file():
            raise ApiError(404, "no_firmware", "that version is not on the hub")
        return FileResponse(path, media_type="application/octet-stream")

    # ---- live view (M3) ----------------------------------------------------------------------------

    live_errors: dict[int | str, dict[str, Any]] = {404: _ERR, 409: _ERR, 429: _ERR, 503: _ERR, **auth_errors}

    @app.post(f"{API_PREFIX}/live", status_code=201, response_model=LiveStarted, responses=live_errors, tags=["live"],
              summary="Start or join a camera's live view; then open the video (and audio) socket within 10 s")
    async def live_start(body: LiveRequest, device_id: Device) -> Response:
        try:
            session = await hub.live.open(body.camera)
        except LiveRefused as exc:
            extra = {"retry_after_s": exc.retry_after_s} if exc.retry_after_s is not None else {}
            return error_response(exc.status, exc.reason, exc.detail, **extra)
        hub.live.specs[(session.sid, device_id)] = VideoSpec(**body.video.model_dump())
        started = LiveStarted(
            sid=session.sid, camera=session.camera_id, state=session.state if session.state == "streaming" else "starting",
            cap_s=int(session.cap_s), video_ws=f"{API_PREFIX}/live/{session.sid}/video",
            audio_ws=f"{API_PREFIX}/live/{session.sid}/audio" if body.audio is not None else None,
        )
        return JSONResponse(started.model_dump(), status_code=201)

    @app.delete(f"{API_PREFIX}/live/{{sid}}", status_code=204, responses=auth_errors, tags=["live"],
                summary="Stop watching. The session ends at once unless someone else watches it")
    async def live_stop(sid: str, device_id: Device) -> Response:
        hub.live.end(sid)
        return Response(status_code=204)

    def ws_device(ws: WebSocket) -> str | None:
        if has_identity_headers(ws.headers.keys()):
            return None
        device_id = ws.headers.get("x-device-id")
        if not hub.devices.authenticate(device_id, ws.headers.get("x-api-key")):
            return None
        return device_id

    @app.websocket(f"{API_PREFIX}/live/{{sid}}/video")
    async def live_video(ws: WebSocket, sid: str) -> None:
        device_id = ws_device(ws)
        session = hub.live.session(sid)
        if device_id is None or session is None:
            await ws.close(code=1008)
            return
        spec = hub.live.specs.pop((sid, device_id), None) or VideoSpec()
        await serve_display_video(ws, session, device_id, spec)

    @app.websocket(f"{API_PREFIX}/live/{{sid}}/audio")
    async def live_audio(ws: WebSocket, sid: str) -> None:
        session = hub.live.session(sid)
        if ws_device(ws) is None or session is None:
            await ws.close(code=1008)
            return
        await serve_display_audio(ws, session)

    # ---- events and heartbeat ---------------------------------------------------------------------

    @app.websocket(f"{API_PREFIX}/device/ws")
    async def device_ws(ws: WebSocket) -> None:
        device_id = ws_device(ws)
        if device_id is None:
            await ws.close(code=1008)
            return
        await ws.accept()
        sub = hub.bus.subscribe("device", device_id)
        hub.devices.socket_opened(device_id)

        def on_text(text: str) -> None:
            try:
                msg = _device_message.validate_json(text)
            except ValidationError as exc:
                log.info("device %s sent a message the hub does not understand: %s", device_id, exc.errors()[0]["msg"])
                return
            if isinstance(msg, messages.StatusMsg):
                hub.devices.heartbeat(device_id, msg.model_dump(exclude={"t"}, exclude_none=True))
            elif isinstance(msg, messages.CmdResultMsg):
                hub.devices.cmd_result(device_id, msg.id, msg.ok, msg.detail)
            elif isinstance(msg, messages.JournalMsg):
                hub.devices.journal(device_id, msg.code, msg.msg, msg.level, msg.ts)

        try:
            # A display sends a status every 30 s; four missed in a row and the link is dead.
            await run_socket(ws, hub, sub, on_text=on_text, silence_timeout=120.0)
        finally:
            hub.bus.unsubscribe(sub)
            hub.devices.socket_closed(device_id)

    return app


async def request_snapshot(hub: Hub, camera_id: str) -> Response:
    """Shared by both listeners: the on-request snapshot with the hub's per-camera gap (5.4)."""
    if hub.config.doc.camera(camera_id) is None:
        raise ApiError(404, "no_camera", "unknown camera")
    gap = hub.config.doc.system.snapshots.on_request_min_gap_s
    now = time.monotonic()
    last = hub.snapshot_requests.get(camera_id)
    if last is not None and now - last < gap:
        return JSONResponse({"status": "cached", "retry_after_s": int(gap - (now - last)) + 1}, status_code=200)
    if not hub.blink.caps.get("snapshot"):
        state = hub.blink.state
        reason = {"not_configured": "blink_not_configured", "needs_login": "blink_needs_login"}.get(state, "blink_unreachable")
        return error_response(503, reason, f"snapshots need Blink, which is {state.replace('_', ' ')}", blink=state)
    # The snapshot takes 10-40 s (the camera wakes up); it runs in the background and its picture
    # arrives as a "still" message like any other.
    hub.snapshot_requests[camera_id] = now
    hub.start_snapshot(camera_id)
    return JSONResponse({"status": "requested"}, status_code=202)
