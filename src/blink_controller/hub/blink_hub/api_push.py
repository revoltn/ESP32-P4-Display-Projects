"""Web routes for phone notifications (kents_plan_v02 section 1): the push key, this person's devices, a test,
their preferences, and the signed picture link a notification shows (webpush.py, prefs.py).

Every route here needs a signed-in user of any role (``access.Require`` through the ``User`` alias, as every
route of the web API); a device or a preference belongs to the person who made it, and an admin may see and
remove anyone's devices. The one exception is ``GET /push/pic/...``: a signed, expiring link to one thumbnail,
listed in ``api_web.OPEN_PATHS`` and let through ``ProxyAuth`` without an identity (it still must come from the
trusted proxy).
"""

from __future__ import annotations

import time
from typing import Annotated

from fastapi import FastAPI, Header, Query
from fastapi.responses import FileResponse, Response
from pydantic import BaseModel, ConfigDict, Field

from . import API_PREFIX
from .access import Viewer, note
from .api_common import ApiError
from .auth import WebUser
from .prefs import Prefs
from . import prefs as prefs_store
from .webpush import EndpointRefused, picture_check

PICTURE_PREFIX = f"{API_PREFIX}/push/pic/"
PICTURE_ROUTE = PICTURE_PREFIX + "{event_id}"

User = Viewer  # any signed-in role (access.py); ownership is checked inside each route


class PushKey(BaseModel):
    key: str = Field(description="The hub's VAPID public key (applicationServerKey), base64url. Made on first use.")
    enabled: bool = Field(description="system.webpush.enabled: when false nothing is sent (a test still is).")
    pictures: bool = Field(description="system.webpush.pictures: notifications may carry the event's thumbnail.")


class SubKeys(BaseModel):
    model_config = ConfigDict(extra="forbid")

    p256dh: str = Field(min_length=80, max_length=100, description="The browser's P-256 public key, base64url.")
    auth: str = Field(min_length=16, max_length=32, description="The browser's 16-byte auth secret, base64url.")


class SubscriptionBody(BaseModel):
    """What PushManager.subscribe() gave the browser (its toJSON()), plus a name for the device."""

    model_config = ConfigDict(extra="ignore")  # toJSON() also carries expirationTime

    endpoint: str = Field(min_length=12, max_length=1024, description="The push service address; https, a known browser push service.")
    keys: SubKeys
    label: str | None = Field(default=None, min_length=1, max_length=60, description="A name for this device; default from the browser.")
    replaces: str | None = Field(default=None, max_length=1024, description="The endpoint this one replaces (pushsubscriptionchange).")


class PushDevice(BaseModel):
    id: int
    user: str
    label: str
    browser: str = Field(description="Browser and system, from the User-Agent when it subscribed.")
    service: str = Field(description="Host name of the push service (never the full endpoint).")
    created: float
    seen: float | None = Field(description="When the app on this device last checked in.")
    last_ok: float | None = Field(description="When a notification last reached the push service for it.")
    fails: int = Field(description="Failed sends in a row.")
    muted: bool
    mine: bool


class PushPerson(BaseModel):
    user: str
    devices: int


class PushDevices(BaseModel):
    devices: list[PushDevice] = Field(description="Your devices; an admin gets everyone's.")
    people: list[PushPerson] | None = Field(description="Admins: devices per person. Null for everyone else.")


class DevicePatch(BaseModel):
    model_config = ConfigDict(extra="forbid")

    label: str | None = Field(default=None, min_length=1, max_length=60)
    muted: bool | None = Field(default=None, description="A muted device gets nothing but tests.")


class PushTestResult(BaseModel):
    devices: int = Field(description="Your devices the test went to.")
    sent: int = Field(description="Accepted by the push service (the phone shows it when it is next online).")
    failed: int
    gone: int = Field(description="Devices the push service said no longer exist; they were removed.")


class PushSendRecord(BaseModel):
    id: int
    user: str
    kind: str
    event: str | None
    camera: str | None
    created: float
    title: str
    reason: str | None = Field(description="Why it was held back (flood_cap), else null.")
    deliveries: list[dict[str, str | int | None]]


class PushLog(BaseModel):
    sends: list[PushSendRecord]


def add_push_routes(app: FastAPI, hub) -> None:  # hub: hub.Hub (not imported: api_web imports this module)
    P = API_PREFIX
    wp = hub.webpush

    def device(row, user: WebUser) -> PushDevice:
        return PushDevice(**wp.sub_json(row, user.user))

    def own_device(sub_id: int, user: WebUser):
        row = wp.sub(sub_id)
        if row is None or (row["user"] != user.user and not user.is_admin):
            raise ApiError(404, "no_device", "no such device of yours")
        return row

    @app.get(f"{P}/push/key", response_model=PushKey, tags=["push"], summary="The hub's Web Push public key, for PushManager.subscribe()")
    async def push_key(user: User) -> PushKey:
        cfg = hub.config.doc.system.webpush
        return PushKey(key=wp.public_key(), enabled=cfg.enabled, pictures=cfg.pictures)

    @app.post(f"{P}/push/subs", response_model=PushDevice, tags=["push"],
              summary="Switch notifications on for this device, or refresh it (upsert by endpoint, for the signed-in user)")
    async def push_subscribe(body: SubscriptionBody, user: User, user_agent: Annotated[str | None, Header()] = None) -> PushDevice:
        try:
            info = wp.subscribe(
                user.user, body.endpoint, body.keys.p256dh, body.keys.auth, ua=user_agent, label=body.label, replaces=body.replaces,
            )
        except EndpointRefused as exc:
            raise ApiError(422, "bad_subscription", str(exc)) from None
        return PushDevice(**info)

    @app.get(f"{P}/push/subs", response_model=PushDevices, tags=["push"], summary="Your devices with notifications on (admins: everyone's)")
    async def push_devices(user: User) -> PushDevices:
        rows = wp.subs(None if user.is_admin else user.user)
        people = None
        if user.is_admin:
            counts: dict[str, int] = {}
            for r in rows:
                counts[r["user"]] = counts.get(r["user"], 0) + 1
            people = [PushPerson(user=u, devices=n) for u, n in sorted(counts.items())]
        return PushDevices(devices=[device(r, user) for r in rows], people=people)

    @app.patch(f"{P}/push/subs/{{sub_id}}", response_model=PushDevice, tags=["push"], summary="Rename or mute one of your devices")
    async def push_device_patch(sub_id: int, body: DevicePatch, user: User) -> PushDevice:
        row = own_device(sub_id, user)
        if row["user"] != user.user:
            raise ApiError(403, "not_yours", "only the owner renames or mutes a device; an admin may remove it")
        wp.update_sub(sub_id, label=body.label, muted=body.muted)
        return device(wp.sub(sub_id), user)

    @app.delete(f"{P}/push/subs/{{sub_id}}", status_code=204, tags=["push"], summary="Switch notifications off for a device (yours; admins: any)")
    async def push_device_delete(sub_id: int, user: User) -> Response:
        row = own_device(sub_id, user)
        wp.delete_sub(sub_id)
        note(owner=row["user"])  # the audit row says whose device it was (access.py)
        if row["user"] != user.user:
            hub.events.record_system("push_device_removed", f"{user.user} removed a notification device of {row['user']}",
                                     data={"by": user.user, "owner": row["user"], "device": sub_id})
        return Response(status_code=204)

    @app.post(f"{P}/push/test", response_model=PushTestResult, tags=["push"], summary="Send a test notification to all your devices now")
    async def push_test(user: User) -> PushTestResult:
        from .webpush import Note

        now = time.time()
        devices = len(wp.subs(user.user))
        if devices == 0:
            raise ApiError(409, "no_devices", "switch notifications on for this device first")
        ids = wp.announce(
            Note(kind="test", title="Test notification", body="If you can read this, notifications reach this device.",
                 ts=now, tag="test", url="/notifications"),
            users=[user.user], now=now, queue=False,
        )
        counts: dict[str, int] = {}
        for send_id in ids:
            for state, n in (await wp.deliver(send_id)).items():
                counts[state] = counts.get(state, 0) + n
        return PushTestResult(devices=devices, sent=counts.get("sent", 0), gone=counts.get("gone", 0),
                              failed=sum(n for s, n in counts.items() if s not in ("sent", "gone")))

    @app.get(f"{P}/push/log", response_model=PushLog, tags=["push"], summary="The latest notifications sent to you (admins: to anyone)")
    async def push_log(user: User, limit: Annotated[int, Query(ge=1, le=100)] = 20) -> PushLog:
        return PushLog(sends=[PushSendRecord(**r) for r in wp.recent(None if user.is_admin else user.user, limit)])

    @app.get(f"{P}/me/prefs", response_model=Prefs, tags=["push"], summary="Your notification preferences (defaults until you change them)")
    async def prefs_get(user: User) -> Prefs:
        return prefs_store.load(hub.db, user.user)

    @app.put(f"{P}/me/prefs", response_model=Prefs, tags=["push"], summary="Replace your notification preferences")
    async def prefs_put(body: Prefs, user: User) -> Prefs:
        return prefs_store.save(hub.db, user.user, body)

    @app.get(PICTURE_ROUTE, tags=["push"],
             summary="A notification's picture by signed link: one event's 320 px thumbnail, for 10 minutes. No sign-in needed",
             responses={200: {"content": {"image/webp": {}}}, 403: {"description": "Bad link"}, 410: {"description": "Link expired"}})
    async def push_picture(
        event_id: str,
        e: Annotated[str, Query(max_length=16, description="Expiry, epoch seconds.")],
        s: Annotated[str, Query(max_length=64, description="Signature.")],
    ) -> Response:
        if not hub.config.doc.system.webpush.pictures:
            raise ApiError(404, "pictures_off", "notification pictures are switched off")
        why = picture_check(wp.picture_key(), event_id, e, s, time.time())
        if why == "link_expired":
            raise ApiError(410, why, "this picture link has expired")
        if why:
            raise ApiError(403, why, "this picture link is not valid")
        path = hub.media.thumb_path(event_id) if hub.events.get_row(event_id) is not None else None
        if path is None or not path.is_file():
            raise ApiError(404, "no_thumb", "no picture for this event")
        return FileResponse(path, media_type="image/webp", headers={"Cache-Control": "private, max-age=600", "Referrer-Policy": "no-referrer"})


__all__ = ["add_push_routes", "PICTURE_PREFIX", "PICTURE_ROUTE"]
