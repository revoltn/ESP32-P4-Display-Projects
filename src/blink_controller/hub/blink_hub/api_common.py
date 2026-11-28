"""Pieces both HTTP surfaces use: errors, ETags, stills, the camera list, the events socket."""

from __future__ import annotations

import asyncio
import logging
import time
from typing import Any, Awaitable, Callable

from fastapi import HTTPException, Request
from fastapi.exceptions import RequestValidationError
from fastapi.responses import FileResponse, JSONResponse, Response
from starlette.websockets import WebSocket, WebSocketDisconnect, WebSocketState

from . import API_PREFIX, __version__, messages
from .events import UNREAD_SQL, Subscription, iso_utc
from .hub import Hub
from .media import Fit, Fmt, MediaError, StillFile, still_etag

log = logging.getLogger(__name__)


class ApiError(HTTPException):
    """An error with a machine-readable ``error`` word; rendered as ``{"error": ..., "detail": ...}``."""

    def __init__(self, status: int, code: str, detail: str = "", headers: dict[str, str] | None = None, **extra: Any) -> None:
        super().__init__(status_code=status, detail=detail or code, headers=headers)
        self.code = code
        self.extra = extra


def error_response(status: int, code: str, detail: str = "", headers: dict[str, str] | None = None, **extra: Any) -> JSONResponse:
    body: dict[str, Any] = {"error": code}
    if detail and detail != code:
        body["detail"] = detail
    body.update(extra)
    return JSONResponse(body, status_code=status, headers=headers)


async def api_error_handler(_: Request, exc: ApiError) -> JSONResponse:
    return error_response(exc.status_code, exc.code, str(exc.detail), exc.headers, **exc.extra)


def validation_handler(status: int):
    """Turn FastAPI's request-validation failure into the hub's error shape with the given status."""

    async def handler(_: Request, exc: RequestValidationError) -> JSONResponse:
        errors = [
            {"loc": ".".join(str(p) for p in err.get("loc", ())), "msg": err.get("msg", "")}
            for err in exc.errors()
        ]
        detail = "; ".join(f"{e['loc']}: {e['msg']}" for e in errors)[:400]
        return error_response(status, "bad_request", detail, errors=errors)

    return handler


# ---- ETags ----------------------------------------------------------------------------------------


def quote_etag(tag: str) -> str:
    return f'"{tag}"'


def etag_listed(header: str | None, tag: str) -> bool:
    """Does an ``If-Match`` / ``If-None-Match`` header name this tag? Weak and strong compare equal."""
    if not header:
        return False
    for item in header.split(","):
        item = item.strip()
        if item == "*":
            return True
        if item.startswith("W/"):
            item = item[2:]
        if item.strip('"') == tag:
            return True
    return False


def single_etag(header: str | None) -> str | None:
    """The tag from an ``If-Match`` header holding exactly one."""
    if not header:
        return None
    item = header.split(",")[0].strip()
    if item.startswith("W/"):
        item = item[2:]
    return item.strip('"') or None


# ---- cameras and stills -----------------------------------------------------------------------------


def highlight_wire(cam: Any) -> dict[str, int]:
    """The camera's tile-highlight settings as viewers read them: seconds per kind, 0 = off.

    ``bell_s`` is the doorbell press (0 for a camera that is not a doorbell), ``mov_s`` immediate movement from
    Blink push, ``clip_s`` a fresh clip. Short keys: the display's parser rejects a whole message on a long one.
    """
    h = cam.highlights
    return {
        "bell_s": h.doorbell.s if h.doorbell.on and cam.type == "doorbell" else 0,
        "mov_s": h.motion.s if h.motion.on else 0,
        "clip_s": h.clip.s if h.clip.on else 0,
    }


def camera_list(hub: Hub, *, for_web: bool, user: str | None = None) -> list[dict[str, Any]]:
    """Cameras in display order: names from the config, state from the store, status from Blink.

    ``user`` (the web listener's caller) makes ``unreviewed`` that person's own count.
    """
    doc = hub.config.doc
    states = {r["id"]: r for r in hub.db.all("SELECT * FROM cameras")}
    stills = {r["id"]: r for r in hub.db.all(
        "SELECT * FROM stills WHERE id IN (SELECT latest_still_id FROM cameras WHERE latest_still_id IS NOT NULL)"
    )}
    unreviewed: dict[str, int] = {}
    if for_web:
        who = user or ""
        for r in hub.db.all(
            f"SELECT camera_id, COUNT(*) AS n FROM events WHERE kind <> 'system' AND {UNREAD_SQL} GROUP BY camera_id",
            (hub.events.read_before(who), who),
        ):
            unreviewed[r["camera_id"]] = r["n"]
    last_alerts = hub.alerts.last_alerts(time.time())
    out = []
    for cam in doc.cameras_sorted():
        state = states.get(cam.id)
        still = stills.get(state["latest_still_id"]) if state is not None and state["latest_still_id"] else None
        status = hub.camera_status.get(cam.id, {})
        item: dict[str, Any] = {
            "id": cam.id,
            "name": cam.name,
            "type": cam.type,
            "order": cam.order,
            "visible": cam.visible,
            "online": status.get("online"),
            "battery": status.get("battery"),
            "last_motion": int(state["last_motion_at"]) if state is not None and state["last_motion_at"] else None,
            "still_etag": still_etag(still["id"]) if still is not None else None,
            "still_ts": int(still["taken_at"]) if still is not None else None,
            "still_source": still["source"] if still is not None else None,
            "last_alert": last_alerts.get(cam.id),
            "armed": status.get("armed"),
            "hl": highlight_wire(cam),
        }
        if for_web:
            item["blink_name"] = cam.blink_name
            item["last_motion_iso"] = iso_utc(state["last_motion_at"]) if state is not None else None
            item["unreviewed"] = unreviewed.get(cam.id, 0)
            item["still"] = None if still is None else {
                "id": still["id"],
                "etag": still_etag(still["id"]),
                "ts": int(still["taken_at"]),
                "taken_at": iso_utc(still["taken_at"]),
                "source": still["source"],
                "width": still["width"],
                "height": still["height"],
                "event": still["event_id"],
                "url": f"{API_PREFIX}/cameras/{cam.id}/still",
            }
        out.append(item)
    return out


async def still_response(
    hub: Hub,
    request: Request,
    still: StillFile | None,
    *,
    width: int | None,
    height: int | None,
    fit: Fit,
    rot: int,
    quality: int,
    fmt: Fmt,
    cache_control: str = "private, no-cache",
) -> Response:
    """A sized rendition of a still, with an ETag that survives across sizes of the same picture."""
    if still is None:
        raise ApiError(404, "no_still", "there is no still for this camera yet")
    tag = still_etag(still.id)
    headers = {
        "ETag": quote_etag(tag),
        "Cache-Control": cache_control,
        "X-Still-Id": still.id,
        "X-Still-Source": still.source,
        "X-Still-Time": str(int(still.taken_at)),
    }
    if etag_listed(request.headers.get("if-none-match"), tag):
        return Response(status_code=304, headers=headers)
    if width is None and height is None and rot == 0 and fmt == "jpeg":
        if not still.path.exists():
            raise ApiError(404, "still_gone", "the still's file is no longer on the share")
        return FileResponse(still.path, media_type="image/jpeg", headers=headers)
    try:
        path = await asyncio.to_thread(
            hub.media.rendition, still, width=width, height=height, fit=fit, rot=rot, quality=quality, fmt=fmt
        )
    except MediaError as exc:
        text = str(exc)
        if text.startswith("cannot read picture"):
            # The decoder's own words can name the file's place on the share: log them, answer without them.
            log.warning("still %s could not be rendered: %s", still.id, text)
            text = "cannot read picture"
        raise ApiError(404 if "gone" in text else 400, "render_failed", text) from None
    return FileResponse(path, media_type="image/webp" if fmt == "webp" else "image/jpeg", headers=headers)


# ---- the events socket ------------------------------------------------------------------------------


def hello(hub: Hub) -> messages.HelloMsg:
    return messages.HelloMsg(ts=int(time.time()), hub_version=__version__, config_etag=hub.config.etag, blink=hub.blink.state)


async def run_socket(
    ws: WebSocket,
    hub: Hub,
    sub: Subscription,
    *,
    on_text: Callable[[str], Awaitable[None] | None],
    silence_timeout: float | None,
) -> None:
    """Pump bus messages to an accepted socket and hand incoming text to ``on_text``.

    Sends ``hello`` first (a client waits at most 10 s for it), and ``ping`` whenever the socket
    has been quiet for ``ws_ping_s``, so the client's 120 s silence timer never fires on a healthy
    link. ``silence_timeout`` closes a socket whose peer has gone quiet (displays send a status
    every 30 s; browsers send nothing and get no timeout).
    """
    await ws.send_text(hello(hub).model_dump_json())

    async def pump() -> None:
        ping_s = hub.settings.ws_ping_s
        while True:
            try:
                payload = await asyncio.wait_for(sub.queue.get(), timeout=ping_s)
            except asyncio.TimeoutError:
                payload = messages.PingMsg(ts=int(time.time())).model_dump_json()
            if sub.overflowed:
                await ws.close(code=1013, reason="too slow")
                return
            await ws.send_text(payload)

    sender = asyncio.create_task(pump())
    try:
        while True:
            receive = asyncio.ensure_future(ws.receive_text())
            done, _ = await asyncio.wait({receive, sender}, timeout=silence_timeout, return_when=asyncio.FIRST_COMPLETED)
            if receive not in done:
                receive.cancel()
                await asyncio.gather(receive, return_exceptions=True)
                if sender not in done and ws.application_state == WebSocketState.CONNECTED:
                    await ws.close(code=1001, reason="silent")
                return
            try:
                text = receive.result()
            except (WebSocketDisconnect, RuntimeError):
                return
            try:
                result = on_text(text)
                if asyncio.iscoroutine(result):
                    await result
            except Exception:
                log.exception("socket: handling a message failed")
    finally:
        sender.cancel()
        await asyncio.gather(sender, return_exceptions=True)
