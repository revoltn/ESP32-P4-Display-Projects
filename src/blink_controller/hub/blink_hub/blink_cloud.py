"""The hub's Blink client: madmachinations' client (vendored), behind the hub's interface.

Picked from the two spike H1 candidates without the H1 run, because it is the one whose sign-in,
token refresh and PIN steps are the library's own code (blinkpy's sign-in is broken upstream and H1
had to write it), and it needs only aiohttp. Adapted from
``spikes/h1_blink_client/h1_blink/backends/madmachinations_backend.py`` and ``interface.py``.

What it does now: sign-in through the web app (Blink's own page, the pasted callback address, a PIN
when Blink asks), the home-screen read every ``poll_s`` seconds with back-off (camera status and the
camera list), on-request snapshots (B12) and live view (``live_open``; the sessions, viewers and
transcoding are in live.py), and, only while both push switches are on, the two calls Blink's push
channel needs (``push_register``, ``push_acknowledge``; spike H4, the child process and the events are
push.py). Arming and storage commands come later and answer "not yet".

Rules kept here (technical approach 5.5, code study 3.2):

- B5: never a sign-in by itself. A refused session becomes ``needs_login`` and stays so until a
  person signs in. The password never reaches the hub; the token file never holds one.
- B4: the session is saved after every token exchange (Blink rotates the refresh token), owner-only.
- B7: commands one at a time, at least 300 ms apart. B9: command polls capped at 90 s.
- B10: status reads every 60-300 s, doubling after failures. B15: no USB clip list (also refused by
  the request guard, blink_guard.py).
- A local brake on sign-in starts and PIN requests, so a confused afternoon cannot earn the 24 h
  lockout one user got (research findings 3.2).
- Live view: B11 no status reads (and no snapshots) while one is open; B22 teardown; B27 the
  live-view token first, upstream's empty token once if the relay refuses it at once; B28 the relay
  serial from the relay address.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import os
import re
import time
from collections.abc import AsyncIterator, Callable
from contextlib import asynccontextmanager
from dataclasses import dataclass
from pathlib import Path
from typing import Any
from urllib.parse import parse_qs, urlsplit

import aiohttp

from . import blink_guard
from ._vendor.blink_live_client import BlinkClient as VendorClient
from ._vendor.blink_live_client.auth import REDIRECT
from ._vendor.blink_live_client.client import PUSH_ID, id_shape
from ._vendor.blink_live_client.errors import ApiError, AuthError, BlinkError, VerificationRequired
from ._vendor.blink_live_client.immis import ImmisStream
from .blink import BlinkClient, BlinkState, BlinkUnavailable, LiveUpstream

log = logging.getLogger(__name__)
# The vendored client logs request labels at DEBUG. They carry no ids or tokens, but nothing from
# it is needed below INFO, whatever BLINK_HUB_LOG_LEVEL says.
logging.getLogger("blink_hub._vendor").setLevel(logging.INFO)

VENDORED_COMMIT = "ef2a7fd3963e69c965ffb5c419e6a08cb7d83179"

COMMAND_MIN_GAP_S = 0.3  # B7
COMMAND_POLL_STEP_S = 1.0  # B9
COMMAND_POLL_CAP_S = 90.0  # B9
SNAPSHOT_REREADS = 6  # B12
SNAPSHOT_REREAD_GAP_S = 2.0  # B12
POLL_MAX_S = 300.0  # B10
SIGN_IN_PER_HOUR, SIGN_IN_PER_DAY = 4, 8
PIN_SENDS_PER_HOUR = 4
SIGN_IN_TTL_S = 900  # the library's own limit for a started sign-in
LIVE_STOP_WAIT_S = 0.3  # B22
LIVE_RELAY_OPEN_S = 20.0
LIVE_REFUSED_WITHIN_S = 10.0  # B27: a relay that drops the real token does so at once
# IMMIS STOP frame: type 0x07, sequence 1, empty payload (ha-blink-plus immis.py STOP_PACKET, via spike H1).
IMMIS_STOP_FRAME = bytes([0x07]) + (1).to_bytes(4, "big") + (0).to_bytes(4, "big")
# Talk, experimental: blinkpy PR #1303 (unmerged; nobody has reported hearing audio at a camera).
# Every IMMIS message is [type u8][sequence u32 BE][payload length u32 BE][payload].
IMMIS_AUDIO = 0x05
IMMIS_SESSION_COMMAND = 0x17  # the "sequence" field carries the sub-command, no payload
IMMIS_START_AUDIO = 3
IMMIS_STOP_AUDIO = 4
IMMIS_AUDIO_SEQUENCE_START = 100_000  # first frame is 100001: kept apart from the keepalive counter
TALK_SEND_TIMEOUT_S = 3.0


def immis_message(kind: int, sequence: int, payload: bytes = b"") -> bytes:
    return bytes([kind]) + sequence.to_bytes(4, "big") + len(payload).to_bytes(4, "big") + payload
_SERIAL_IN_RELAY = re.compile(r"__IMDS_([A-Za-z0-9]{1,16})")

_GROUPS = {"camera": "cameras", "doorbell": "doorbells", "owl": "owls"}


@dataclass(frozen=True)
class BlinkCamera:
    """One device on Blink's home screen, as the hub needs it."""

    key: str  # "<network>_<kind>_<id>": stable across renames
    name: str
    kind: str  # camera | doorbell | owl
    online: bool
    battery: str | None  # "ok" | "low" | None
    model: str | None
    armed: bool | None = None  # its network's armed state from the same read; None = Blink did not say


class _Gate:
    """B7: one command at a time per account, at least COMMAND_MIN_GAP_S apart."""

    def __init__(self) -> None:
        self._lock = asyncio.Lock()
        self._last_end: float | None = None

    @asynccontextmanager
    async def slot(self):
        async with self._lock:
            if self._last_end is not None:
                wait = COMMAND_MIN_GAP_S - (time.monotonic() - self._last_end)
                if wait > 0:
                    await asyncio.sleep(wait)
            try:
                yield
            finally:
                self._last_end = time.monotonic()


class _PrivateJson:
    """A small JSON file only the hub's user can read (folder 0700, file 0600), written atomically."""

    def __init__(self, path: Path) -> None:
        self.path = path

    def load(self) -> dict:
        try:
            value = json.loads(self.path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            return {}
        except (OSError, ValueError):
            log.warning("blink: %s is unreadable; treating it as empty", self.path.name)
            return {}
        return value if isinstance(value, dict) else {}

    def save(self, value: dict) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(self.path.parent, 0o700)
        except OSError:
            pass
        tmp = self.path.with_name(f".{self.path.name}.tmp")
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as out:
            json.dump(value, out, indent=1, sort_keys=True)
        os.replace(tmp, self.path)

    def delete(self) -> None:
        self.path.unlink(missing_ok=True)


def _has_password(node: Any) -> bool:
    if isinstance(node, dict):
        return any("passw" in str(k).lower() or _has_password(v) for k, v in node.items())
    if isinstance(node, list):
        return any(_has_password(v) for v in node)
    return False


def _battery(row: dict) -> str | None:
    value = row.get("battery_state", row.get("battery"))
    if isinstance(value, str) and value:
        return "low" if value.lower() in ("low", "critical", "replace") else "ok"
    return None


def parse_cameras(raw: dict) -> list[BlinkCamera]:
    """The devices on a home-screen document. Rows without usable ids are skipped, not guessed."""
    out: list[BlinkCamera] = []
    armed = {
        str(n.get("id", "")): n["armed"]
        for n in raw.get("networks") or []
        if isinstance(n, dict) and type(n.get("armed")) is bool
    }
    for group, kind in (("cameras", "camera"), ("doorbells", "doorbell"), ("owls", "owl")):
        for row in raw.get(group) or []:
            if not isinstance(row, dict):
                continue
            ident, network = str(row.get("id", "")), str(row.get("network_id", ""))
            if not (ident.isdigit() and network.isdigit()):
                continue
            out.append(
                BlinkCamera(
                    key=f"{network}_{kind}_{ident}",
                    name=str(row.get("name", "")).strip(),
                    kind=kind,
                    # Same reading as the library: only an explicit "offline" is offline.
                    online=row.get("status") != "offline",
                    battery=_battery(row),
                    model=str(row["type"]) if row.get("type") else None,
                    armed=armed.get(network),
                )
            )
    return out


def _sync_modules(raw: dict) -> list[dict[str, Any]]:
    out = []
    for row in raw.get("sync_modules") or []:
        if isinstance(row, dict):
            out.append({
                "name": str(row.get("name", "")),
                "online": row.get("status") != "offline" if row.get("status") else None,
                "local_storage": row.get("local_storage_status"),
            })
    return out


def _match_key(name: str) -> str:
    return re.sub(r"[^a-z0-9]", "", name.casefold())


class CloudBlink(BlinkClient):
    def __init__(
        self,
        state_dir: Path,
        *,
        poll_s: float = 120.0,
        on_state: Callable[[BlinkState], None] | None = None,
        on_cameras: Callable[[list[BlinkCamera]], None] | None = None,
        client_class: type[VendorClient] = VendorClient,
        allow_local: bool = False,
        push_gate: Callable[[], bool] | None = None,
    ) -> None:
        self._dir = state_dir
        self._session_file = _PrivateJson(state_dir / "session.json")
        self._brake_file = _PrivateJson(state_dir / "brake.json")
        self._poll_s = min(max(poll_s, 1.0), POLL_MAX_S)
        self._on_state = on_state
        self._on_cameras = on_cameras
        self._client_class = client_class
        self._allow_local = allow_local
        # Spike H4: asked at every request; the guard opens the two push paths only while it says yes.
        self._push_gate = push_gate

        self.requests = blink_guard.RequestCounter()
        self._http: aiohttp.ClientSession | None = None
        self._client: VendorClient | None = None
        self._gate = _Gate()
        self._state: BlinkState = "needs_login"
        self._verification: str | None = None
        self._detail = ""
        self._resumed = False  # the library's initialize() has run for this session
        self._raw_home: dict | None = None
        self._cameras: list[BlinkCamera] = []
        self._modules: list[dict[str, Any]] = []
        self._home_at: float | None = None
        self._sign_in_started_at: float | None = None
        self._wake = asyncio.Event()
        self._task: asyncio.Task | None = None
        self._failures = 0
        self._live_open = 0  # live views open now (B11: no status reads meanwhile)

    # ---- interface: state -------------------------------------------------------------------------

    @property
    def state(self) -> BlinkState:
        return self._state

    @property
    def caps(self) -> dict[str, bool]:
        ok = self._state == "ok"
        # talk: experimental (blinkpy PR #1303's framing, never heard at a camera before); offered
        # inside a live view only, and nothing goes to Blink until a person unmutes the microphone.
        return {"snapshot": ok, "live": ok, "talk": ok, "arm": False}

    def describe(self) -> dict[str, Any]:
        signed_in = self._client is not None and bool(self._client.auth.state.get("refresh_token"))
        return {
            "state": self._state,
            "caps": self.caps,
            "client": "madmachinations/blink (vendored)",
            "signed_in": signed_in,
            "verification": self._verification,
            "detail": self._detail,
            "sign_in_pending": self._sign_in_pending(),
            "status_read_at": _iso(self._home_at),
            "poll_s": self._poll_s,
            "cameras": [
                {"name": c.name, "kind": c.kind, "online": c.online, "battery": c.battery, "armed": c.armed}
                for c in self._cameras
            ],
            "sync_modules": self._modules,
            "requests_last_hour": self.requests.per_hour(),
            "sign_ins_left_this_hour": max(0, SIGN_IN_PER_HOUR - self._brake_count("sign_in", 3600)),
            "live_open": self._live_open,
        }

    def cameras(self) -> list[BlinkCamera]:
        return list(self._cameras)

    def bind(self, on_state: Callable[[BlinkState], None] | None = None,
             on_cameras: Callable[[list[BlinkCamera]], None] | None = None) -> None:
        self._on_state = on_state or self._on_state
        self._on_cameras = on_cameras or self._on_cameras

    def _set(self, state: BlinkState, detail: str = "", verification: str | None = None) -> None:
        changed = state != self._state or verification != self._verification
        self._state, self._detail, self._verification = state, detail, verification
        if changed:
            log.info("blink: %s%s%s", state, f" ({verification} PIN wanted)" if verification else "",
                     f": {detail}" if detail else "")
            if self._on_state is not None:
                self._on_state(state)

    # ---- lifecycle -------------------------------------------------------------------------------

    async def start(self) -> None:
        self._http = blink_guard.new_session(self.requests, allow_local=self._allow_local, push_gate=self._push_gate)
        saved = self._session_file.load()
        if _has_password(saved):
            log.error("blink: the session file holds a password field; it is ignored and deleted")
            self._session_file.delete()
            saved = {}
        self._client = self._client_class(self._http, saved, self._save_session)
        self._client.observer = self._observe
        if saved.get("refresh_token"):
            self._state = "unreachable"  # until the first read says otherwise
            self._detail = "resuming the saved session"
        else:
            self._state = "needs_login"
            self._detail = "not signed in yet"
        self._task = asyncio.create_task(self._run(), name="blink-status")

    async def stop(self) -> None:
        if self._task is not None:
            self._task.cancel()
            await asyncio.gather(self._task, return_exceptions=True)
            self._task = None
        if self._http is not None:
            await self._http.close()
            self._http = None

    async def _save_session(self, state: dict) -> None:
        """The library calls this after every token exchange or refresh (B4)."""
        if _has_password(state):
            raise BlinkError("refusing to store a password")
        await asyncio.to_thread(self._session_file.save, dict(state))

    def _observe(self, kind: str, data: dict) -> None:
        if kind == "homescreen":
            self._raw_home = data

    # ---- the status loop (B10) ----------------------------------------------------------------------

    def _wants_reads(self) -> bool:
        client = self._client
        return (
            client is not None
            and bool(client.auth.state.get("refresh_token"))
            and self._verification is None
            and self._state in ("ok", "unreachable")
        )

    async def _run(self) -> None:
        while True:
            delay = self._poll_s
            if self._live_open:
                delay = 10.0  # B11: no status read during a live view; look again shortly after it ends
            elif self._wants_reads():
                try:
                    await self._read_status()
                    self._failures = 0
                    self._set("ok")
                except VerificationRequired as exc:
                    self._set("needs_login", "Blink wants a PIN before it answers", exc.kind)
                except AuthError:
                    self._resumed = False
                    self._set("needs_login", "Blink no longer accepts the saved session; sign in again")
                except (BlinkError, blink_guard.ForbiddenRequest, aiohttp.ClientError, TimeoutError) as exc:
                    self._failures += 1
                    delay = min(POLL_MAX_S, self._poll_s * 2 ** min(self._failures, 4))
                    log.warning("blink: status read failed: %s (in %s); next try in %.0f s", _plain(exc), _where(exc), delay)
                    self._set("unreachable", _plain(exc))
                except Exception:  # never let the loop die
                    log.exception("blink: status read failed")
                    self._failures += 1
                    delay = POLL_MAX_S
                    self._set("unreachable", "unexpected error; see the hub log")
            try:
                await asyncio.wait_for(self._wake.wait(), timeout=delay)
            except TimeoutError:
                pass
            self._wake.clear()

    async def _read_status(self) -> None:
        client = self._client
        assert client is not None
        self._raw_home = None
        if not self._resumed:
            await client.initialize()  # region, account, PIN checks, then one home-screen read
            self._resumed = True
        else:
            await client.discover()
        self._take_home(self._raw_home or {})

    def _take_home(self, raw: dict) -> None:
        self._cameras = parse_cameras(raw)
        self._modules = _sync_modules(raw)
        self._home_at = time.time()
        if self._on_cameras is not None:
            try:
                self._on_cameras(list(self._cameras))
            except Exception:
                log.exception("blink: the hub could not take the camera list")

    def poke(self) -> None:
        """Read the status now instead of at the next interval."""
        self._wake.set()

    # ---- sign-in (B1, B5) -----------------------------------------------------------------------

    def _brake(self) -> dict[str, list[float]]:
        data = self._brake_file.load()
        now = time.time()
        return {k: [t for t in v if isinstance(t, (int, float)) and now - t < 86400] for k, v in data.items() if isinstance(v, list)}

    def _brake_count(self, kind: str, window_s: float) -> int:
        now = time.time()
        return sum(1 for t in self._brake().get(kind, []) if now - t < window_s)

    def _brake_take(self, kind: str, per_hour: int, per_day: int | None = None) -> None:
        hour = self._brake_count(kind, 3600)
        day = self._brake_count(kind, 86400)
        if hour >= per_hour or (per_day is not None and day >= per_day):
            raise BlinkUnavailable(
                "too_many_attempts",
                "Too many tries for now. Blink locks an account for a day after repeated sign-ins, "
                "so the hub waits: try again in an hour.",
            )
        data = self._brake()
        data.setdefault(kind, []).append(time.time())
        self._brake_file.save(data)

    def _sign_in_pending(self) -> bool:
        return self._sign_in_started_at is not None and time.monotonic() - self._sign_in_started_at < SIGN_IN_TTL_S

    def _need_client(self) -> VendorClient:
        if self._client is None:
            raise BlinkUnavailable("not_started", "the hub's Blink client has not started")
        return self._client

    async def login_start(self) -> dict[str, Any]:
        client = self._need_client()
        self._brake_take("sign_in", SIGN_IN_PER_HOUR, SIGN_IN_PER_DAY)
        url = client.auth.begin_login()
        self._sign_in_started_at = time.monotonic()
        # The device identity (hardware_id) stays the same for every sign-in from this hub.
        await self._save_session(client.auth.state)
        return {"url": url, "expires_in_s": SIGN_IN_TTL_S, "callback_prefix": REDIRECT}

    async def login_complete(self, callback_url: str) -> None:
        client = self._need_client()
        pasted = (callback_url or "").strip()
        if not self._sign_in_pending():
            raise BlinkUnavailable("no_sign_in", "No sign-in is waiting (it lasts 15 minutes). Press Start sign-in again.")
        parts = urlsplit(pasted)
        query = parse_qs(parts.query)
        if f"{parts.scheme}://{parts.netloc}{parts.path}" != REDIRECT or "code" not in query or "state" not in query:
            if "error" in query:
                raise BlinkUnavailable("sign_in_refused", "Blink's page reported an error instead of a sign-in. Start again.")
            raise BlinkUnavailable(
                "bad_callback",
                f"That is not the address Blink's page ended on. It starts with {REDIRECT}?code=",
            )
        # A fresh sign-in may be another account: forget the old account's region and ids.
        for name in ("account_id", "client_id", "tier", "email"):
            client.auth.state.pop(name, None)
        self._resumed = False
        try:
            await client.auth.complete_login(pasted)
        except AuthError as exc:
            self._sign_in_started_at = None
            raise BlinkUnavailable("sign_in_refused", f"{exc}.") from None
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None
        self._sign_in_started_at = None
        await self._after_sign_in()

    async def _after_sign_in(self) -> None:
        client = self._need_client()
        self._raw_home = None
        try:
            await client.initialize()
        except VerificationRequired as exc:
            self._set("needs_login", "Blink wants a PIN for this sign-in", exc.kind)
            return
        except AuthError:
            self._set("needs_login", "Blink refused the new session; sign in again")
            raise BlinkUnavailable("sign_in_refused", "Blink refused the new session. Start again.") from None
        except BlinkError as exc:
            log.warning("blink: first read after the sign-in failed: %s (in %s)", _plain(exc), _where(exc))
            self._set("unreachable", _plain(exc))
            self.poke()
            return
        self._resumed = True
        self._failures = 0
        self._take_home(self._raw_home or {})
        self._set("ok")
        self.poke()

    async def verification_send(self) -> None:
        client = self._need_client()
        kind = self._verification
        if kind is None:
            raise BlinkUnavailable("no_pin_wanted", "Blink is not asking for a PIN.")
        self._brake_take("pin_send", PIN_SENDS_PER_HOUR)
        try:
            async with self._gate.slot():
                await client.send_pin(kind)
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None

    async def verification_submit(self, pin: str) -> None:
        client = self._need_client()
        kind = self._verification
        if kind is None:
            raise BlinkUnavailable("no_pin_wanted", "Blink is not asking for a PIN.")
        if not re.fullmatch(r"[0-9]{4,10}", pin or ""):
            raise BlinkUnavailable("bad_pin", "The PIN is 4 to 10 digits.")
        try:
            async with self._gate.slot():
                await client.verify_pin(kind, pin)
        except VerificationRequired:
            raise BlinkUnavailable("bad_pin", "Blink did not accept that PIN. Check it, or ask for a new one.") from None
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None
        self._verification = None
        await self._after_sign_in()

    async def logout(self) -> None:
        """Forget the session on this hub. Blink may still list the signed-in device in its app."""
        self._session_file.delete()
        if self._client is not None:
            keep = {"hardware_id": self._client.auth.state.get("hardware_id")}
            self._client.auth.state.clear()
            self._client.auth.state.update(keep)
            self._client.devices, self._client.modules, self._client.networks = {}, {}, {}
        self._resumed = False
        self._cameras, self._modules, self._home_at = [], [], None
        self._set("needs_login", "signed out")

    async def refresh(self) -> None:
        client = self._need_client()
        try:
            await client.auth.token(rejected=client.auth.state.get("access_token") or "none")
        except AuthError:
            self._set("needs_login", "Blink no longer accepts the saved session; sign in again")
            raise BlinkUnavailable("needs_login", "sign in again") from None
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None

    # ---- reads ----------------------------------------------------------------------------------

    def _ready(self) -> VendorClient:
        client = self._need_client()
        if self._state == "needs_login":
            raise BlinkUnavailable("needs_login", "Blink needs a sign-in on the System page")
        if self._state != "ok":
            raise BlinkUnavailable("unreachable", self._detail or "Blink cannot be reached right now")
        return client

    async def home(self) -> dict[str, Any]:
        client = self._ready()
        self._raw_home = None
        try:
            await client.discover()
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None
        self._take_home(self._raw_home or {})
        return {"cameras": [c.__dict__ for c in self._cameras], "sync_modules": self._modules}

    async def storage_status(self, sync_module: str) -> dict[str, Any]:
        raise BlinkUnavailable("not_yet", "Blink's storage calls come with spike H3")

    async def command_status(self, network: str, command_id: str) -> dict[str, Any]:
        client = self._ready()
        try:
            return await client.command(int(network), int(command_id))
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None

    # ---- commands -------------------------------------------------------------------------------

    def _device(self, client: VendorClient, camera: str):
        """The library's device for a camera name (the hub passes the Blink name)."""
        key = _match_key(camera)
        found = [d for d in client.devices.values() if _match_key(d.name) == key or d.key == camera]
        if len(found) != 1:
            raise BlinkUnavailable("no_such_camera", "Blink lists no camera with that name; check its name in the Blink app")
        return found[0]

    async def snapshot(self, camera: str) -> bytes:
        """B12: ask, wait for the command, re-read until the picture reference changes, download."""
        client = self._ready()
        if self._live_open:
            raise BlinkUnavailable("live_busy", "a live view is open; the Sync Module does one job at a time")
        device = self._device(client, camera)
        if not device.online:
            raise BlinkUnavailable("camera_offline", "Blink lists this camera as offline")
        before = device.thumbnail
        prefix = "" if device.kind == "camera" else "/api/v1"
        path = f"{prefix}/accounts/{client.account_id}/networks/{device.network_id}/{_GROUPS[device.kind]}/{device.id}/thumbnail"
        try:
            async with self._gate.slot():
                reply = await client.request("POST", path)
            command_id = reply.get("id", reply.get("command_id")) if isinstance(reply, dict) else None
            if command_id is not None and str(command_id).isdigit():
                await self._wait_command(client, device.network_id, int(command_id))
            for attempt in range(SNAPSHOT_REREADS):
                self._raw_home = None
                await client.discover()
                self._take_home(self._raw_home or {})
                current = client.devices.get(device.key)
                if current is None:
                    raise BlinkUnavailable("no_such_camera", "the camera disappeared from Blink's list")
                if current.thumbnail and current.thumbnail != before:
                    url = client.thumbnail_path(current)
                    if url:
                        try:
                            image = await client.resource(url, 4 * 1024 * 1024)
                        except ApiError as exc:
                            if exc.status not in (404, 409):
                                raise
                        else:
                            if image.startswith(b"\xff\xd8"):
                                return image
                if attempt < SNAPSHOT_REREADS - 1:
                    await asyncio.sleep(SNAPSHOT_REREAD_GAP_S)
        except AuthError:
            self._resumed = False
            self._set("needs_login", "Blink no longer accepts the saved session; sign in again")
            raise BlinkUnavailable("needs_login", "Blink needs a sign-in on the System page") from None
        except ApiError as exc:
            hint = " (the Sync Module is busy; try again in a minute)" if exc.status == 409 else ""
            raise BlinkUnavailable("blink_refused", f"Blink answered HTTP {exc.status}{hint}") from None
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None
        raise BlinkUnavailable("no_new_picture", "Blink did not deliver a new picture in time")

    async def _wait_command(self, client: VendorClient, network_id: int, command_id: int) -> None:
        """B9: poll in 1 s steps, give up at 90 s."""
        deadline = time.monotonic() + COMMAND_POLL_CAP_S
        while True:
            status = await client.command(network_id, command_id)
            if status.get("status") == "failed":
                raise BlinkUnavailable("command_failed", "Blink reports that the camera did not take the picture")
            if status.get("complete") is True or status.get("status") == "complete":
                return
            if time.monotonic() >= deadline:
                raise BlinkUnavailable("command_timeout", "the camera did not answer within 90 s")
            await asyncio.sleep(COMMAND_POLL_STEP_S)

    async def arm(self, network: str, on: bool) -> None:
        raise BlinkUnavailable("not_yet", "arming from the hub is not written yet")

    async def live_open(self, camera: str) -> LiveUpstream:
        """Ask Blink for a live view and return the relay connection (not yet reading)."""
        client = self._ready()
        device = self._device(client, camera)
        if not device.online:
            raise BlinkUnavailable("camera_offline", "Blink lists this camera as offline")
        if not device.serial:
            raise BlinkUnavailable("blink_refused", "Blink gave no serial number for this camera; live view needs one")
        try:
            async with self._gate.slot():
                reply = await client.liveview(device)
        except AuthError:
            self._resumed = False
            self._set("needs_login", "Blink no longer accepts the saved session; sign in again")
            raise BlinkUnavailable("needs_login", "Blink needs a sign-in on the System page") from None
        except ApiError as exc:
            hint = " (the Sync Module is busy, perhaps with the Blink app; try again in a minute)" if exc.status in (409, 423, 429) else ""
            raise BlinkUnavailable("blink_refused", f"Blink answered HTTP {exc.status}{hint}") from None
        except BlinkError as exc:
            raise BlinkUnavailable("unreachable", _plain(exc)) from None
        if not isinstance(reply, dict) or not str(reply.get("server", "")).startswith("immis://"):
            if isinstance(reply, dict) and reply.get("code") == 307:
                raise BlinkUnavailable("blink_refused", "the Sync Module is busy; try again in a minute")
            raise BlinkUnavailable("blink_refused", "Blink answered without a live-view relay")
        self._live_open += 1
        return _CloudLive(self, client, device, reply)

    def _live_closed(self) -> None:
        self._live_open = max(0, self._live_open - 1)
        if not self._live_open:
            self.poke()  # the status read skipped during the live view (B11)

    async def storage_eject(self, sync_module: str) -> None:
        raise BlinkUnavailable("not_yet", "Blink's storage calls come with spike H3")

    async def storage_mount(self, sync_module: str) -> None:
        raise BlinkUnavailable("not_yet", "Blink's storage calls come with spike H3")

    # ---- push (spike H4) --------------------------------------------------------------------------

    def _push_allowed(self) -> bool:
        return bool(self._push_gate and self._push_gate())

    def push_context(self) -> dict[str, Any]:
        client = self._client
        if client is None:
            return {}
        account = client.auth.state.get("client_id")
        header = client.header_client_id_shape
        return {
            "account_id": str(client.auth.state["account_id"]) if client.auth.state.get("account_id") is not None else None,
            "tier": client.auth.state.get("tier"),
            "header_shape": header,
            "account_shape": None if account is None else id_shape(account),
            "same": None if account is None or client.header_client_id is None else str(account) == client.header_client_id,
        }

    def _push_id(self, client: VendorClient, source: str) -> tuple[str, str]:
        """(the client id, which source gave it). The shapes of both are in the error when neither is usable."""
        if source not in ("auto", "header", "account"):
            raise BlinkUnavailable("no_client_id", f"push: unknown client id source {source!r}")
        header = client.header_client_id
        account = client.auth.state.get("client_id")
        account = str(account) if account is not None and PUSH_ID.fullmatch(str(account)) else None
        order = {"auto": ("header", "account"), "header": ("header",), "account": ("account",)}[source]
        for name in order:
            value = header if name == "header" else account
            if value:
                return value, name
        ctx = self.push_context()
        raise BlinkUnavailable(
            "no_client_id",
            f"push: no usable Blink client id (home-screen header: {ctx.get('header_shape') or 'absent'}; "
            f"account: {ctx.get('account_shape') or 'absent'}; source setting: {source})",
        )

    def _push_failed(self, exc: BaseException, what: str, via: str) -> BlinkUnavailable:
        if isinstance(exc, AuthError):
            self._resumed = False
            self._set("needs_login", "Blink no longer accepts the saved session; sign in again")
            return BlinkUnavailable("needs_login", "Blink needs a sign-in on the System page")
        if isinstance(exc, blink_guard.ForbiddenRequest):
            return BlinkUnavailable("not_allowed", _plain(exc))
        if isinstance(exc, ApiError):
            return BlinkUnavailable("blink_refused", f"push: Blink answered HTTP {exc.status} to {what} (client id from the {via})")
        return BlinkUnavailable("unreachable", f"push: {what} failed: {_plain(exc)}")

    async def push_register(self, token: str, source: str = "auto") -> dict[str, Any]:
        """Bind the hub's FCM token to its Blink sign-in: the one call to Blink that push needs (once per token)."""
        if not self._push_allowed():
            raise BlinkUnavailable("not_allowed", "push is off: it needs system.push_events and BLINK_HUB_PUSH=1")
        client = self._ready()
        if client.header_client_id is None and source != "account" and not self._live_open:
            await self.home()  # the header comes with a home-screen read (upstream does the same)
        cid, via = self._push_id(client, source)
        try:
            async with self._gate.slot():
                await client.associate_push_token(token, cid)
        except (AuthError, blink_guard.ForbiddenRequest, ApiError, BlinkError, aiohttp.ClientError, TimeoutError) as exc:
            raise self._push_failed(exc, "the token registration", via) from None
        log.info("blink: push token registered with Blink (client id from the %s, %s)", via, id_shape(cid))
        return {"source": via, "shape": id_shape(cid)}

    async def push_acknowledge(self, receipt: dict[str, Any], source: str = "auto") -> None:
        if not self._push_allowed():
            raise BlinkUnavailable("not_allowed", "push is off")
        client = self._ready()
        cid, via = self._push_id(client, source)
        try:
            async with self._gate.slot():
                await client.acknowledge_push(receipt, cid)
        except (AuthError, blink_guard.ForbiddenRequest, ApiError, BlinkError, aiohttp.ClientError, TimeoutError) as exc:
            raise self._push_failed(exc, "a push receipt", via) from None


class _CloudLive(LiveUpstream):
    """One live view: the relay connection and Blink's command for it."""

    def __init__(self, cloud: CloudBlink, client: VendorClient, device: Any, reply: dict) -> None:
        self.network = str(device.network_id)
        self._cloud, self._client, self._device = cloud, client, device
        self._server = str(reply["server"])
        self._token = str(reply.get("liveview_token") or "")
        command = reply.get("command_id", reply.get("id"))
        self._command_id = int(command) if str(command).isdigit() else None
        try:
            self._poll_s = min(15.0, max(1.0, float(reply.get("polling_interval") or 5)))
        except (TypeError, ValueError):
            self._poll_s = 5.0
        found = _SERIAL_IN_RELAY.search(self._server)
        self._serial = found.group(1) if found else str(device.serial)  # B28
        self._stream: ImmisStream | None = None
        self._last_stream: ImmisStream | None = None  # kept by close() so talk can still log what came
        self._closed = False
        self.token_used: str | None = None  # "real" or "empty", for the log
        self._audio_seq = IMMIS_AUDIO_SEQUENCE_START
        self._talk_starts = self._talk_frames = self._talk_bytes = 0

    async def packets(self) -> AsyncIterator[bytes]:
        tokens = [("real", self._token), ("empty", "")] if self._token else [("empty", "")]
        for attempt, (label, token) in enumerate(tokens):
            last = attempt == len(tokens) - 1
            stream = ImmisStream(self._server, self._serial, token)
            try:
                async with asyncio.timeout(LIVE_RELAY_OPEN_S):
                    await stream.__aenter__()
            except (BlinkError, TimeoutError) as exc:
                raise BlinkUnavailable("relay_failed", _plain(exc) if isinstance(exc, BlinkError) else "the relay did not answer") from None
            self._stream, self.token_used = stream, label
            opened, media = time.monotonic(), False
            try:
                async for payload in stream.packets():
                    media = True
                    yield payload
            except BlinkError as exc:
                quick = time.monotonic() - opened < LIVE_REFUSED_WITHIN_S
                if media or last or not quick:
                    raise BlinkUnavailable("relay_ended" if media else "relay_failed", _plain(exc)) from None
                log.info("blink: the live-view relay closed at once with the live-view token; trying once without it (B27)")
            finally:
                if not media and not last:
                    await stream.close()
                    self._stream = None
        raise BlinkUnavailable("relay_failed", "the relay sent nothing")

    async def ended(self) -> str:
        if self._command_id is None:
            await asyncio.Event().wait()  # nothing to watch; the session's own timers end it
        while True:
            await asyncio.sleep(self._poll_s)
            try:
                async with self._cloud._gate.slot():
                    status = await self._client.command(self._device.network_id, self._command_id)
            except (BlinkError, aiohttp.ClientError, TimeoutError):
                continue  # one failed poll does not end a live view
            if status.get("complete") is True or status.get("status") in ("complete", "failed"):
                return "blink_ended"

    # ---- talk (experimental) -----------------------------------------------------------------------

    def _talk_writer(self):
        stream = self._stream
        writer = getattr(stream, "writer", None)
        if self._closed or stream is None or writer is None or writer.is_closing():
            raise BlinkUnavailable("talk_unavailable", "the live view is not connected")
        return stream, writer

    async def _talk_write(self, writer, data: bytes) -> None:
        writer.write(data)
        try:
            await asyncio.wait_for(writer.drain(), TALK_SEND_TIMEOUT_S)
        except (OSError, TimeoutError):
            raise BlinkUnavailable("talk_failed", "the relay did not take the audio") from None

    async def talk_start(self, wait_s: float) -> bytes | None:
        # The camera sends 0x18 (and 0x0C) at session start too (Teethree89 PR #29), so only a message
        # that arrives after this start counts as the answer; the 0x0C kept from earlier does not.
        stream, writer = self._talk_writer()
        mark = getattr(stream, "control_total", 0)
        self._talk_starts += 1
        await self._talk_write(writer, immis_message(IMMIS_SESSION_COMMAND, IMMIS_START_AUDIO))
        deadline = time.monotonic() + wait_s
        while True:
            total, fresh = self.talk_observed(mark)
            for _, kind, head in fresh:
                if kind in (0x0C, 0x18):
                    return head
            mark = total
            if time.monotonic() >= deadline or self._stream is not stream:
                return None
            await asyncio.sleep(0.02)

    async def talk_send(self, adts_frame: bytes) -> None:
        _, writer = self._talk_writer()
        self._audio_seq = (self._audio_seq + 1) & 0xFFFFFFFF
        self._talk_frames += 1
        self._talk_bytes += len(adts_frame)
        await self._talk_write(writer, immis_message(IMMIS_AUDIO, self._audio_seq, adts_frame))

    async def talk_raw(self, message: bytes) -> None:
        _, writer = self._talk_writer()
        if message[:1] == bytes([IMMIS_AUDIO]) and len(message) >= 9:
            self._audio_seq = int.from_bytes(message[1:5], "big")
            self._talk_frames += 1
            self._talk_bytes += len(message) - 9
        await self._talk_write(writer, message)

    async def talk_stop(self) -> None:
        with contextlib.suppress(BlinkUnavailable):
            _, writer = self._talk_writer()
            await self._talk_write(writer, immis_message(IMMIS_SESSION_COMMAND, IMMIS_STOP_AUDIO))

    def talk_observed(self, after: int) -> tuple[int, list[tuple[float, int, bytes]]]:
        stream = self._stream or self._last_stream
        total = int(getattr(stream, "control_total", 0) or 0)
        ring = list(getattr(stream, "control", None) or ())
        if total < after:  # a new relay connection (the empty-token retry) restarted the count
            after = 0
        new = min(total - after, len(ring))
        return total, ring[len(ring) - new:] if new > 0 else []

    def talk_diagnostics(self) -> dict[str, Any]:
        kinds = getattr(self._stream or self._last_stream, "kinds_seen", None) or {}
        return {
            "start_commands": self._talk_starts, "frames": self._talk_frames, "bytes": self._talk_bytes,
            "last_sequence": self._audio_seq, "token": self.token_used,
            "other_message_types": {f"0x{k:02x}": n for k, n in sorted(kinds.items())},
        }

    async def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        stream, self._stream = self._stream, None
        self._last_stream = stream or self._last_stream
        try:
            if stream is not None:
                writer = stream.writer
                if writer is not None and not writer.is_closing():
                    with contextlib.suppress(Exception):
                        writer.write(IMMIS_STOP_FRAME)
                        await asyncio.wait_for(writer.drain(), 3)
                    await asyncio.sleep(LIVE_STOP_WAIT_S)
                with contextlib.suppress(Exception):
                    await stream.close()
            if self._command_id is not None:
                path = (f"/accounts/{self._client.account_id}/networks/{int(self._device.network_id)}"
                        f"/commands/{self._command_id}/done")
                try:
                    async with self._cloud._gate.slot():
                        await self._client.request("POST", path)
                except Exception as exc:  # teardown never fails the caller
                    log.info("blink: marking the live-view command done failed: %s", _plain(exc))
        finally:
            self._cloud._live_closed()


def _plain(exc: BaseException) -> str:
    """The library's messages are fixed strings without ids or addresses; keep them short."""
    if isinstance(exc, ApiError):
        return f"Blink answered HTTP {exc.status}"
    if isinstance(exc, blink_guard.ForbiddenRequest):
        return str(exc)
    if isinstance(exc, (aiohttp.ClientError, TimeoutError)):
        return "Blink cannot be reached"
    text = str(exc) or type(exc).__name__
    return text[:160]


def _where(exc: BaseException) -> str:
    """Where an error was raised: file, function and line of the innermost frame. No values."""
    tb, last = exc.__traceback__, None
    while tb is not None:
        last, tb = tb, tb.tb_next
    if last is None:
        return "?"
    code = last.tb_frame.f_code
    return f"{Path(code.co_filename).name}:{code.co_name}:{last.tb_lineno}"


def _iso(ts: float | None) -> str | None:
    if ts is None:
        return None
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ts))
