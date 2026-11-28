"""Candidate 2: madmachinations' standalone client, vendored at ef2a7fd.

The vendored package is h1_blink/_vendor/blink_live_client (MIT; LICENSE,
NOTICE and PROVENANCE.md are beside it). Two local changes are marked in its
files: the push-registration methods are removed, and the relay auth header can
carry the live-view token.

How the client is used here:

* Sign-in, token refresh, HTTP retries for GETs, region lookup, PIN
  verification, discovery, thumbnails, the live-view request and the relay
  connection are the library's own calls, unchanged.
* `BlinkClient.capture_snapshot()` is not called: it accepts an unchanged
  thumbnail reference once the command has completed, which is looser than rule
  B12. The request and the download are made with the library's `request()`,
  `thumbnail_path()` and `resource()`, and the waiting is interface.py's.
* The library has no "command done" call and no storage status/eject/mount
  calls. Those go through `BlinkClient.request()` with the app's paths from the
  API contract.
* Not vendored at all: push receiver, recordings archive, RTSP server, media
  gateway, the library's own command line and its file storage.
"""

from __future__ import annotations

import asyncio
import dataclasses
import time
from collections.abc import AsyncIterator
from typing import Any
from urllib.parse import parse_qs, urljoin, urlsplit

from .. import rules
from .._vendor.blink_live_client import BlinkClient
from .._vendor.blink_live_client.auth import REDIRECT
from .._vendor.blink_live_client.errors import (
    ApiError,
    AuthError,
    BlinkError,
    VerificationRequired,
)
from .._vendor.blink_live_client.immis import ImmisStream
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
from ..model import Camera, Home, SyncModule, parse_home
from ..redact import REGISTRY
from ..reqlog import RequestLog
from ..tokenstore import TokenStore

VENDORED_COMMIT = "ef2a7fd3963e69c965ffb5c419e6a08cb7d83179"
_GROUPS = {"camera": "cameras", "doorbell": "doorbells", "owl": "owls"}
_HINTS = {
    403: "Blink may want a verification PIN: run verify-pin",
    406: "wrong region host, or Blink did not accept this client",
    409: "the sync module is busy or the command conflicts; wait before trying again",
    429: "rate limited: stop and wait before any further call",
}


class MadmachinationsAccess(BlinkAccess):
    name = "madmachinations"
    library = f"madmachinations/blink blink_live_client at {VENDORED_COMMIT[:7]} (vendored)"
    command_status_style = "app"

    def __init__(
        self,
        session,
        store: TokenStore,
        log: RequestLog,
        *,
        _test_root: str | None = None,
    ) -> None:
        super().__init__()
        self._store = store
        self._log = log
        client_class = BlinkClient
        if _test_root:
            # Tests only: point the client at a server on 127.0.0.1, as the
            # library's own tests do. The library insists on https for media, so
            # that one check is restated for the plain-HTTP test server.
            class LocalClient(BlinkClient):
                @property
                def root(self) -> str:
                    return _test_root

                def resource_url(self, path: str) -> str:
                    url = urljoin(self.root + "/", path)
                    if urlsplit(url).netloc != urlsplit(self.root).netloc:
                        raise BlinkError("Refused media destination outside account REST origin")
                    return url

            client_class = LocalClient
        self._client = client_class(session, store.load(), self._save)
        self._client.observer = self._observe
        self._raw_home: dict | None = None
        self._login_state = ""
        self._register_secrets(self._client.auth.state)

    # ----------------------------------------------------------------- helpers
    def _register_secrets(self, state: dict) -> None:
        REGISTRY.add(state.get("access_token"))
        REGISTRY.add(state.get("refresh_token"))
        REGISTRY.add(state.get("hardware_id"), "serial")
        REGISTRY.add(state.get("email"), "address")
        for name in ("account_id", "client_id"):
            REGISTRY.add(state.get(name), "id")

    async def _save(self, state: dict) -> None:
        """The library calls this after every token exchange or refresh (B4)."""
        self._store.save(state)
        self._register_secrets(state)

    def _observe(self, kind: str, data: dict) -> None:
        if kind == "homescreen":
            self._raw_home = data

    def _problem(self, what: str, error: BaseException) -> SpikeError:
        """Translate the library's errors. Its messages are fixed strings."""
        if isinstance(error, VerificationRequired):
            return VerificationNeeded(error.kind)
        if isinstance(error, AuthError):
            status = self._log.last_status("")
            return NeedsLogin(f"{what}: {error} (last HTTP status {status})")
        if isinstance(error, ApiError):
            hint = _HINTS.get(error.status)
            return SpikeError(
                f"{what}: Blink answered HTTP {error.status}" + (f" ({hint})" if hint else "")
            )
        return SpikeError(f"{what}: {error}")

    def _require_session(self) -> None:
        state = self._client.auth.state
        if not state.get("refresh_token"):
            raise NeedsLogin("not signed in with the madmachinations backend")
        if not state.get("account_id") or not state.get("tier"):
            raise NeedsLogin(
                "sign-in with the madmachinations backend is not finished (no region yet)"
            )

    def _device(self, camera: Camera):
        device = self._client.devices.get(camera.key)
        if device is None:
            raise SpikeError("the library does not know this camera; read the home screen first")
        return device

    @property
    def _account(self) -> int:
        return self._client.account_id

    # ----------------------------------------------------------------- sign-in
    def login_start(self) -> str:
        url = self._client.auth.begin_login()
        self._login_state = parse_qs(urlsplit(url).query)["state"][0]
        # B2: the device identity is kept even if this sign-in is not finished.
        self._store.save(dict(self._client.auth.state))
        return url

    def login_expected_state(self) -> tuple[str, str]:
        if not self._login_state:
            raise SpikeError("no sign-in has been started")
        return REDIRECT, self._login_state

    async def login_complete(self, callback_url: str) -> None:
        try:
            await self._client.auth.complete_login(callback_url)
        except BlinkError as error:
            raise self._problem("sign-in", error) from None
        await self.verification_check()

    async def verification_check(self) -> None:
        """The library's initialize(): region lookup, account record, discovery."""
        if not self._client.auth.state.get("refresh_token"):
            raise NeedsLogin("not signed in with the madmachinations backend")
        try:
            await self._client.initialize()
        except BlinkError as error:
            raise self._problem("account check", error) from None

    async def verification_send(self, kind: str) -> None:
        try:
            async with self.gate.slot():
                await self._client.send_pin(kind)
        except BlinkError as error:
            raise self._problem("PIN request", error) from None

    async def verification_submit(self, kind: str, pin: str) -> None:
        try:
            async with self.gate.slot():
                await self._client.verify_pin(kind, pin)
        except VerificationRequired:
            raise SpikeError("Blink did not accept that PIN") from None
        except BlinkError as error:
            raise self._problem("PIN check", error) from None

    # ------------------------------------------------------------------ tokens
    async def refresh(self) -> None:
        auth = self._client.auth
        if not auth.state.get("refresh_token"):
            raise NeedsLogin("not signed in with the madmachinations backend")
        try:
            # Naming the current token as rejected is how the library forces a refresh.
            await auth.token(rejected=auth.state.get("access_token") or "none")
        except BlinkError as error:
            raise self._problem("token refresh", error) from None

    def session_summary(self) -> dict[str, Any]:
        state = self._client.auth.state
        expiry = state.get("expires_at")
        return {
            "signed_in": bool(state.get("refresh_token") and state.get("account_id")),
            "access_token_expires_in_s": int(expiry - time.time()) if expiry else None,
            "region": state.get("tier"),
            "oauth_profile": "android",
            "token_file_saves_this_run": self._store.saves,
        }

    # ------------------------------------------------------------------- reads
    async def home(self) -> Home:
        self._require_session()
        self._raw_home = None
        try:
            await self._client.discover()
        except BlinkError as error:
            raise self._problem("home screen", error) from None
        raw = self._raw_home or {}
        REGISTRY.add_document(raw)
        home = parse_home(raw, endpoint="GET /api/v4/accounts/<id>/homescreen")
        for key, device in self._client.devices.items():
            home.library_view[key] = sorted(
                field.name
                for field in dataclasses.fields(device)
                if getattr(device, field.name) is not None
            )
        return home

    # ---------------------------------------------------------------- commands
    async def _snapshot_request(self, camera: Camera) -> CommandRef | None:
        self._require_session()
        # Path as in the library's capture_snapshot().
        prefix = "" if camera.kind == "camera" else "/api/v1"
        path = (
            f"{prefix}/accounts/{self._account}/networks/{camera.network_id}/"
            f"{_GROUPS[camera.kind]}/{camera.id}/thumbnail"
        )
        try:
            reply = await self._client.request("POST", path)
        except BlinkError as error:
            raise self._problem("snapshot request", error) from None
        return command_ref(reply, camera.network_id)

    async def _thumbnail_bytes(self, camera: Camera) -> bytes | None:
        self._require_session()
        try:
            url = self._client.thumbnail_path(self._device(camera))
            if url is None:
                return None
            return await self._client.resource(url, 4 * 1024 * 1024)
        except ApiError as error:
            if error.status in (404, 409):
                return None
            raise self._problem("thumbnail download", error) from None
        except BlinkError as error:
            raise self._problem("thumbnail download", error) from None

    async def _command_status_raw(self, network_id: int, command_id: int) -> Any:
        self._require_session()
        try:
            return await self._client.command(network_id, command_id)
        except BlinkError as error:
            raise self._problem("command status", error) from None

    async def _command_done(self, network_id: int, command_id: int) -> None:
        """Not a library feature. The app's path (API contract: POST
        accounts/{account}/networks/{network}/commands/{command}/done)."""
        self._require_session()
        path = f"/accounts/{self._account}/networks/{int(network_id)}/commands/{int(command_id)}/done"
        try:
            await self._client.request("POST", path)
        except BlinkError as error:
            raise self._problem("command done", error) from None

    async def _live_start(self, camera: Camera) -> LiveTicket:
        self._require_session()
        try:
            reply = await self._client.liveview(self._device(camera))
        except BlinkError as error:
            raise self._problem("live-view request", error) from None
        if not isinstance(reply.get("server"), str) or not reply["server"]:
            raise SpikeError("live-view request: the reply names no relay")
        REGISTRY.add_document(reply)
        REGISTRY.add(reply["server"])
        ticket = LiveTicket(
            camera_key=camera.key,
            network_id=int(reply.get("network_id") or camera.network_id),
            command_id=_maybe_int(reply.get("command_id", reply.get("id"))),
            server=reply["server"],
            token=str(reply.get("liveview_token") or ""),
            polling_interval_s=float(reply.get("polling_interval") or 5),
            duration_s=_maybe_int(reply.get("duration")),
            extended_duration_s=_maybe_int(reply.get("extended_duration")),
            session_type=reply.get("type"),
            raw=dict(reply),
        )
        REGISTRY.add(ticket.serial_in_url, "serial")
        return ticket

    def open_relay(self, ticket: LiveTicket, camera: Camera, token_mode: str) -> Relay:
        # B28: the relay checks the serial in its own address, not the home screen's.
        serial = ticket.serial_in_url or camera.serial
        return MadmachinationsRelay(
            ticket.server, serial, ticket.token if token_mode == "real" else ""
        )

    # ----------------------------------------------------------- storage (H3)
    def _storage_path(self, module: SyncModule, leaf: str) -> str:
        known = self._client.modules.get(module.id)
        if known is None:
            raise SpikeError("the library does not know this sync module; read the home screen first")
        return f"{self._client.storage_path(known)}/{leaf}"

    async def _storage_get(self, module: SyncModule, leaf: str) -> dict:
        self._require_session()
        try:
            return await self._client.request("GET", self._storage_path(module, leaf))
        except BlinkError as error:
            raise self._problem(f"storage {leaf}", error) from None

    async def _storage_post(self, module: SyncModule, leaf: str) -> dict:
        self._require_session()
        try:
            # request(), not the library's _storage_request(): that one repeats a
            # refused POST up to three times, and this spike sends a command once.
            return await self._client.request("POST", self._storage_path(module, leaf))
        except BlinkError as error:
            raise self._problem(f"storage {leaf}", error) from None

    async def close(self) -> None:
        return None


def _maybe_int(value: Any) -> int | None:
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


class MadmachinationsRelay(Relay):
    """The library's ImmisStream: pinned vendor certificate, START frame required
    before media, keep-alive every 10 s, 25 s stall limit."""

    tls_verified = True

    def __init__(self, server: str, serial: str, token: str) -> None:
        self._server, self._serial, self._token = server, serial, token
        self._stream: ImmisStream | None = None
        self._packets = 0
        self.error: str | None = None
        self.diagnostics: dict[str, Any] = {}

    async def open(self) -> None:
        try:
            self._stream = ImmisStream(self._server, self._serial, self._token)
            await self._stream.__aenter__()
        except BlinkError as error:
            self._stream = None
            raise SpikeError(str(error)) from None

    async def chunks(self) -> AsyncIterator[bytes]:
        if self._stream is None:
            return
        try:
            async for payload in self._stream.packets():
                self._packets += 1
                yield payload
        except BlinkError as error:
            self.error = str(error)

    async def send_stop(self) -> bool:
        writer = self._stream.writer if self._stream else None
        if writer is None or writer.is_closing():
            return False
        writer.write(rules.IMMIS_STOP_FRAME)
        await asyncio.wait_for(writer.drain(), 3)
        return True

    async def close(self) -> None:
        if self._stream is not None:
            await self._stream.close()
        self.diagnostics = {"media_frames": self._packets, "relay_error": self.error}
