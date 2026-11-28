"""Candidate 1: blinkpy 0.25.9, pinned, with the local patches in blinkpy_patches.py.

How blinkpy is used here, and what is deliberately not used:

* `Blink.start()` and `Blink.refresh()` are never called. They sign in by
  themselves (B5), send a "network update" command to the sync module, read
  every camera's config, download every thumbnail and, on a Sync Module 2 with
  a USB drive, request the clip list and have new clips uploaded to the cloud
  (B15, B16). This backend builds a bare `Blink` object and calls the functions
  in `blinkpy.api` one at a time.
* Camera objects are made from home-screen rows with `extract_config_info()`;
  `BlinkCamera.get_thumbnail()` and the patched `BlinkLiveStream` do the work.
* Calls blinkpy has no function for go through its generic `api.http_get` /
  `api.http_post`: the storage calls (from the app's API contract) and the PIN
  verification calls (paths as in madmachinations' client.py, MIT).
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import time
from collections.abc import AsyncIterator
from typing import Any

from blinkpy import api as bp_api
from blinkpy.blinkpy import Blink
from blinkpy.camera import BlinkCamera, BlinkCameraMini, BlinkDoorbell
from blinkpy.sync_module import BlinkSyncModule

from .. import rules
from ..interface import (
    BlinkAccess,
    CommandRef,
    LiveTicket,
    NeedsLogin,
    Relay,
    SpikeError,
    VerificationNeeded,
    command_ref,
)
from ..model import CAMERA_STATUS_FIELDS, Camera, Home, SyncModule, parse_home, status_fields
from ..redact import REGISTRY
from ..reqlog import RequestLog
from ..tokenstore import TokenStore
from . import blinkpy_patches as patches
from .hosted_login import PROFILES, HostedLogin

_BP_CAMERA_TYPE = {"camera": "default", "doorbell": "doorbell", "owl": "mini"}
_BP_CAMERA_CLASS = {"camera": BlinkCamera, "doorbell": BlinkDoorbell, "owl": BlinkCameraMini}
_HINTS = {
    403: "Blink may want a verification PIN: run verify-pin",
    406: "wrong region host, or Blink did not accept this client",
    409: "the sync module is busy or the command conflicts; wait before trying again",
    429: "rate limited: stop and wait before any further call",
}


def _http_problem(what: str, status: Any) -> SpikeError:
    hint = _HINTS.get(status) if isinstance(status, int) else None
    return SpikeError(f"{what}: Blink answered HTTP {status}" + (f" ({hint})" if hint else ""))


class BlinkpyAccess(BlinkAccess):
    name = "blinkpy"
    library = f"blinkpy {patches.PINNED_BLINKPY} (PyPI) + local patches P1-P6"
    command_status_style = "legacy"

    def __init__(
        self,
        session,
        store: TokenStore,
        log: RequestLog,
        *,
        oauth_profile: str | None = None,
        _test_root: str | None = None,
        _test_token_url: str | None = None,
    ) -> None:
        super().__init__()
        self._store = store
        self._log = log
        self._test_root = _test_root
        state = store.load()
        profile = PROFILES[oauth_profile or state.get("oauth_profile") or "android"]
        self._blink = Blink(session=session)
        # blinkpy made its own Auth above; it is replaced before any call is made.
        self._auth = patches.SpikeAuth(
            state, session, profile=profile, on_tokens=self._save, last_status=log.last_status
        )
        self._blink.auth = self._auth
        if _test_token_url:
            self._auth.token_url = _test_token_url
        if _test_root:
            self._auth.tier_url = lambda tier: f"{_test_root}/api/v1/users/tier_info"
        self._hosted: HostedLogin | None = None
        self._account_info: dict = {}
        self._register_secrets()
        self._ready_urls()

    # ----------------------------------------------------------------- helpers
    def _register_secrets(self) -> None:
        REGISTRY.add(self._auth.token)
        REGISTRY.add(self._auth.refresh_token)
        REGISTRY.add(self._auth.hardware_id, "serial")
        for value in (self._auth.account_id, self._auth.client_id, self._auth.user_id):
            REGISTRY.add(value, "id")

    def _save(self) -> None:
        self._store.save(self._auth.export_state())
        self._register_secrets()

    def _ready_urls(self) -> None:
        if self._auth.region_id:
            self._blink.setup_urls()
            if self._test_root:
                self._blink.urls.base_url = self._test_root

    def _require_session(self) -> None:
        if not self._auth.token or not self._auth.region_id or not self._auth.account_id:
            raise NeedsLogin("not signed in with the blinkpy backend")
        if self._blink.urls is None:
            self._ready_urls()

    def _bp_camera(self, camera: Camera):
        """A blinkpy camera object for one home-screen row. No network traffic."""
        sync = BlinkSyncModule(self._blink, "h1", camera.network_id, [])
        bp_camera = _BP_CAMERA_CLASS[camera.kind](sync)
        bp_camera.extract_config_info(camera.raw)
        return bp_camera

    @property
    def _root(self) -> str:
        return self._blink.urls.base_url

    # ----------------------------------------------------------------- sign-in
    def login_start(self) -> str:
        self._hosted = HostedLogin(self._auth.profile, self._auth.hardware_id)
        url = self._hosted.start()
        # B2: the device identity is kept even if this sign-in is not finished.
        self._store.save(self._auth.export_state())
        return url

    def login_expected_state(self) -> tuple[str, str]:
        if self._hosted is None:
            raise SpikeError("no sign-in has been started")
        return self._auth.profile.redirect_uri, self._hosted.expected_state

    async def login_complete(self, callback_url: str) -> None:
        if self._hosted is None:
            raise SpikeError("no sign-in has been started")
        code, verifier = self._hosted.consume(callback_url)
        await self._auth.exchange_code(code, verifier)
        await self._auth.discover_region()
        self._ready_urls()
        await self.verification_check()

    async def verification_check(self) -> None:
        """Not a blinkpy feature. One GET of the account record, as the app does."""
        self._require_session()
        info = await bp_api.http_get(self._blink, f"{self._root}/api/v2/users/info")
        status = self._log.last_status("/users/info")
        if status != 200 or not isinstance(info, dict):
            raise _http_problem("account record", status)
        self._account_info = info
        REGISTRY.add_document(info)
        if info.get("client_id") is not None:
            self._auth.client_id = info["client_id"]
            self._save()
        if info.get("client_verification_required"):
            raise VerificationNeeded("client")
        if info.get("phone_verification_required") or info.get("account_verification_required"):
            raise VerificationNeeded("account")

    def _pin_paths(self, kind: str) -> tuple[str, str]:
        if kind == "client":
            client = self._auth.client_id
            if not str(client).isdigit():
                raise SpikeError("Blink has not told us this client's id yet")
            trusted = self._account_info.get("trust_device_enabled", True)
            verify = (
                f"/api/v5/clients/{client}/client_verification/pin/verify"
                if trusted
                else f"/api/v4/clients/{client}/pin/verify"
            )
            return f"/api/v5/clients/{client}/client_verification/pin/resend", verify
        if kind == "account":
            return "/api/v4/users/pin/resend", "/api/v4/users/pin/verify"
        raise SpikeError("unknown verification kind")

    async def verification_send(self, kind: str) -> None:
        resend, _ = self._pin_paths(kind)
        async with self.gate.slot():
            await bp_api.http_post(self._blink, f"{self._root}{resend}", data="{}")
        status = self._log.last_status("/pin/resend")
        if status != 200:
            raise _http_problem("PIN request", status)

    async def verification_submit(self, kind: str, pin: str) -> None:
        if not (pin.isascii() and pin.isdigit() and 4 <= len(pin) <= 10):
            raise SpikeError("a verification PIN is 4 to 10 digits")
        _, verify = self._pin_paths(kind)
        if kind == "client" and self._account_info.get("trust_device_enabled", True):
            body: dict[str, Any] = {"pin": pin, "trusted": True}
        else:
            body = {
                "pin": pin,
                "email": self._account_info.get("email"),
                "device_identifier": self._auth.hardware_id,
                "client_name": "H1 spike",
            }
        async with self.gate.slot():
            reply = await bp_api.http_post(
                self._blink, f"{self._root}{verify}", data=json.dumps(body)
            )
        status = self._log.last_status("/pin/verify")
        if status != 200 or not isinstance(reply, dict):
            raise _http_problem("PIN check", status)
        if reply.get("valid") is False or reply.get("require_new_pin"):
            raise SpikeError("Blink did not accept that PIN")

    # ------------------------------------------------------------------ tokens
    async def refresh(self) -> None:
        if not self._auth.refresh_token:
            raise NeedsLogin("not signed in with the blinkpy backend")
        await self._auth.refresh_tokens(refresh=True, force=True)

    def session_summary(self) -> dict[str, Any]:
        expiry = self._auth.expiration_date
        return {
            "signed_in": bool(self._auth.token and self._auth.region_id),
            "access_token_expires_in_s": int(expiry - time.time()) if expiry else None,
            "region": self._auth.region_id,
            "oauth_profile": self._auth.profile.name,
            "refreshes_this_run": self._auth.refreshes,
            "token_file_saves_this_run": self._store.saves,
        }

    # ------------------------------------------------------------------- reads
    async def home(self) -> Home:
        self._require_session()
        # force=True: blinkpy's throttle would otherwise sleep up to 5 s here.
        response = await bp_api.request_homescreen(self._blink, force=True)
        status = getattr(response, "status", None) or self._log.last_status("/homescreen")
        if response is None or status != 200:
            raise _http_problem("home screen", status)
        client_id = self._auth.client_id
        try:
            # blinkpy: parse the body, take Client-Id and User-Id from the headers.
            await self._blink.validate_homescreen(response)
        except Exception:
            raise SpikeError("home screen: the reply was not JSON") from None
        if self._auth.client_id is None:
            self._auth.client_id = client_id  # blinkpy overwrites it with a missing header
        self._register_secrets()  # the Client-Id and User-Id headers are identifiers too
        raw = self._blink.homescreen
        REGISTRY.add_document(raw)
        home = parse_home(raw, endpoint="GET /api/v3/accounts/<id>/homescreen")
        for camera in home.cameras:
            attributes = self._bp_camera(camera).attributes
            home.library_view[camera.key] = sorted(
                name for name, value in attributes.items() if value not in (None, [], "unknown")
            )
        return home

    async def camera_config(self, camera: Camera) -> dict | None:
        """blinkpy reads a battery camera's full status from a per-camera call."""
        self._require_session()
        if camera.kind != "camera":
            return None  # doorbell config is blinkpy pull request 1342, not released
        reply = await bp_api.request_camera_info(self._blink, camera.network_id, camera.id)
        status = self._log.last_status("/config")
        try:
            row = reply["camera"][0]
        except (TypeError, KeyError, IndexError):
            raise _http_problem("camera config", status) from None
        REGISTRY.add_document(row)
        return {
            "endpoint": "GET /network/<id>/camera/<id>/config",
            "fields": status_fields(row, CAMERA_STATUS_FIELDS),
            "raw": row,
        }

    # ---------------------------------------------------------------- commands
    async def _snapshot_request(self, camera: Camera) -> CommandRef | None:
        self._require_session()
        # blinkpy posts, then waits for the command itself (1 s steps, 120 tries).
        reply = await bp_api.request_new_image(
            self._blink,
            camera.network_id,
            camera.id,
            camera_type=_BP_CAMERA_TYPE[camera.kind],
            force=True,
        )
        status = self._log.last_status("/thumbnail")
        ref = command_ref(reply, camera.network_id)
        if status not in (200, 201, 202) or ref is None:
            code = reply.get("code") if isinstance(reply, dict) else None
            problem = _http_problem("snapshot request", status)
            raise SpikeError(f"{problem}" + (f"; Blink code {code}" if code else ""))
        return ref

    async def _thumbnail_bytes(self, camera: Camera) -> bytes | None:
        self._require_session()
        url = patches.thumbnail_url(
            self._root, self._auth.account_id, camera.network_id, camera.type, camera.id,
            camera.thumbnail,
        )
        if url is None:
            return None
        response = await self._bp_camera(camera).get_thumbnail(url)
        status = getattr(response, "status", None)
        if response is None or status in (404, 409):
            return None
        if status != 200:
            raise _http_problem("thumbnail download", status)
        data = await response.read()
        if len(data) > 8 * 1024 * 1024:
            raise SpikeError("thumbnail download: larger than 8 MiB")
        return data

    async def _command_status_raw(self, network_id: int, command_id: int) -> Any:
        self._require_session()
        reply = await bp_api.request_command_status(self._blink, network_id, command_id)
        if not isinstance(reply, dict):
            raise _http_problem("command status", self._log.last_status("/command/"))
        return reply

    async def _command_done(self, network_id: int, command_id: int) -> None:
        self._require_session()
        await bp_api.request_command_done(self._blink, network_id, command_id)
        status = self._log.last_status("/done")
        if status not in (200, 201, 202, 204):
            raise _http_problem("command done", status)

    async def _live_start(self, camera: Camera) -> LiveTicket:
        self._require_session()
        # P6 (documented monkey-patch, for the length of this one call): blinkpy
        # waits for a command after every camera action, the live-view request
        # included. A live-view command stays "running" for the whole session,
        # so that wait would block for up to 120 s whenever the reply carries
        # both `id` and `network_id`. blinkpy's own test reply carries neither,
        # which is the only reason released blinkpy returns at once.
        original = bp_api.wait_for_command

        async def no_wait(blink, json_data) -> bool:
            return False

        bp_api.wait_for_command = no_wait
        try:
            reply = await bp_api.request_camera_liveview(
                self._blink,
                camera.network_id,
                camera.id,
                camera_type=_BP_CAMERA_TYPE[camera.kind],
            )
        finally:
            bp_api.wait_for_command = original
        status = self._log.last_status("/liveview")
        if status not in (200, 201, 202) or not isinstance(reply, dict) or not reply.get("server"):
            code = reply.get("code") if isinstance(reply, dict) else None
            problem = _http_problem("live-view request", status)
            raise SpikeError(f"{problem}" + (f"; Blink code {code}" if code else ""))
        REGISTRY.add_document(reply)
        REGISTRY.add(reply.get("server"))
        raw = dict(reply)
        raw["_blinkpy_would_have_waited"] = bool(reply.get("id") and reply.get("network_id"))
        ticket = LiveTicket(
            camera_key=camera.key,
            network_id=int(reply.get("network_id") or camera.network_id),
            command_id=_maybe_int(reply.get("command_id", reply.get("id"))),
            server=str(reply["server"]),
            token=str(reply.get("liveview_token") or ""),
            polling_interval_s=float(reply.get("polling_interval") or 15),
            duration_s=_maybe_int(reply.get("duration")),
            extended_duration_s=_maybe_int(reply.get("extended_duration")),
            session_type=reply.get("type"),
            raw=raw,
        )
        REGISTRY.add(ticket.serial_in_url, "serial")
        return ticket

    def open_relay(self, ticket: LiveTicket, camera: Camera, token_mode: str) -> Relay:
        bp_camera = self._bp_camera(camera)
        # B28: the relay checks the serial in its own address, not the home screen's.
        bp_camera.serial = ticket.serial_in_url or camera.serial
        return BlinkpyRelay(bp_camera, ticket, token_mode)

    # ----------------------------------------------------------- storage (H3)
    def _storage_url(self, module: SyncModule, leaf: str) -> str:
        return (
            f"{self._root}/api/v1/accounts/{self._auth.account_id}/networks/"
            f"{module.network_id}/sync_modules/{module.id}/local_storage/{leaf}"
        )

    async def _storage_get(self, module: SyncModule, leaf: str) -> dict:
        self._require_session()
        reply = await bp_api.http_get(self._blink, self._storage_url(module, leaf))
        status = self._log.last_status(f"/local_storage/{leaf}")
        if status != 200 or not isinstance(reply, dict):
            raise _http_problem(f"storage {leaf}", status)
        return reply

    async def _storage_post(self, module: SyncModule, leaf: str) -> dict:
        self._require_session()
        reply = await bp_api.http_post(self._blink, self._storage_url(module, leaf))
        status = self._log.last_status(f"/local_storage/{leaf}")
        if status not in (200, 201, 202) or not isinstance(reply, dict):
            raise _http_problem(f"storage {leaf}", status)
        return reply

    async def close(self) -> None:
        return None


def _maybe_int(value: Any) -> int | None:
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


class _QueueSink:
    """Stands in for the local TCP client that blinkpy's recv() writes to, so the
    stream reaches the recorder without a loopback socket in between."""

    def __init__(self) -> None:
        self.queue: asyncio.Queue[bytes | None] = asyncio.Queue()
        self._closed = False

    def is_closing(self) -> bool:
        return self._closed

    def write(self, data: bytes) -> None:
        self.queue.put_nowait(bytes(data))

    async def drain(self) -> None:
        return None

    def close(self) -> None:
        self._closed = True


class BlinkpyRelay(Relay):
    """blinkpy's BlinkLiveStream (patched P4, P5) without its local TCP server
    and without its poll(): polling and "command done" are the recorder's job."""

    tls_verified = False  # blinkpy connects with certificate checks switched off

    def __init__(self, bp_camera, ticket: LiveTicket, token_mode: str) -> None:
        self._stream = patches.PatchedBlinkLiveStream(
            bp_camera, ticket.raw, token_mode=token_mode
        )
        self._sink = _QueueSink()
        self._tasks: list[asyncio.Task] = []
        self.error: str | None = None
        self.diagnostics: dict[str, Any] = {}

    async def open(self) -> None:
        self._stream.clients.append(self._sink)
        await self._stream.auth()  # blinkpy: TLS connect, then the 122-byte auth header
        self._tasks = [
            asyncio.create_task(self._receive()),
            asyncio.create_task(self._stream.send()),  # blinkpy: keep-alive and stats
        ]

    async def _receive(self) -> None:
        try:
            await self._stream.recv()
        except asyncio.CancelledError:
            raise
        except Exception as error:
            self.error = type(error).__name__
        finally:
            self._sink.queue.put_nowait(None)

    async def chunks(self) -> AsyncIterator[bytes]:
        while True:
            item = await self._sink.queue.get()
            if item is None:
                self.error = self.error or self._stream.recv_error
                return
            yield item

    async def send_stop(self) -> bool:
        writer = self._stream.target_writer
        if writer is None or writer.is_closing():
            return False
        writer.write(rules.IMMIS_STOP_FRAME)
        await asyncio.wait_for(writer.drain(), 3)
        return True

    async def close(self) -> None:
        for task in self._tasks:
            task.cancel()
        for task in self._tasks:
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await task
        self._sink.close()
        self._stream.stop()
        self.diagnostics = {
            "frame_types": {
                f"0x{kind:02x}": count
                for kind, count in sorted(self._stream.msgtype_counts.items())
            },
            "resync_skipped_bytes": self._stream.resync_skipped_bytes,
            "relay_error": self.error or self._stream.recv_error,
        }
