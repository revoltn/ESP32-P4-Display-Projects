"""The one interface the hub's `blink` module exposes (technical approach 5.5).

`BlinkAccess` carries the rules that hold whichever library is underneath:
commands serialised and spaced (B7), command polling with a cap (B9), the
snapshot wait (B12), and no automatic full login (B5). A backend supplies only
the primitives, each made with its own library's calls.

Methods that belong to later spikes are declared here and raise
`NotInThisSpike`: `arm` (milestone M2), `push_register` (spike H4, which needs
the owner's consent and is deliberately not written), and any live-view intent
other than "liveview".
"""

from __future__ import annotations

import asyncio
import time
from abc import ABC, abstractmethod
from collections.abc import AsyncIterator
from dataclasses import dataclass, field
from typing import Any, ClassVar

from . import rules
from .model import Camera, Home, SyncModule


class SpikeError(Exception):
    """A failure with a message that is safe to print (no ids, tokens or addresses)."""


class NeedsLogin(SpikeError):
    """Blink no longer accepts the saved session. Only a person can sign in again (B5)."""


class VerificationNeeded(SpikeError):
    """Blink wants a one-time PIN for this client or account before REST calls work."""

    def __init__(self, kind: str) -> None:
        self.kind = kind
        super().__init__(f"Blink asks for a {kind} verification PIN")


class AutomaticLoginForbidden(SpikeError):
    """Code tried to start a full sign-in by itself. This must never happen (B5)."""


class ForbiddenRequest(SpikeError):
    """A request this spike must never send was stopped before it left the machine."""


class CapRefused(SpikeError):
    """A rate cap or cooldown from 5.4 / 5.6 refuses this action for now."""

    def __init__(self, message: str, wait_s: float = 0.0) -> None:
        self.wait_s = wait_s
        super().__init__(message)


class CommandFailed(SpikeError):
    pass


class CommandTimeout(SpikeError):
    pass


class NotInThisSpike(NotImplementedError):
    """Declared by the 5.5 interface, implemented by a later spike or milestone."""


@dataclass(frozen=True)
class CommandRef:
    network_id: int
    command_id: int


@dataclass(frozen=True)
class CommandStatus:
    complete: bool
    failed: bool
    # For a live view: the child command for our id is no longer "new"/"running".
    ended: bool
    raw: dict = field(repr=False, default_factory=dict)


def read_command_status(
    raw: Any, command_id: int | None = None, *, style: str = "app"
) -> CommandStatus:
    """Read a command poll the way the library that made it would.

    style "app" (madmachinations, client.py wait_command and gateway.py _monitor):
    the reply is {complete, status, ...}; "failed" is a status string; a live
    view has ended once the command is complete or failed.

    style "legacy" (blinkpy, api.py wait_for_command and livestream.py poll): the
    reply is {complete, status_code, commands: [{id, state_condition, ...}]};
    any status_code other than 908 is a failure; a live view has ended once the
    child command with our id is no longer "new" or "running".
    """
    if not isinstance(raw, dict):
        return CommandStatus(False, True, True, {})
    complete = raw.get("complete") is True or raw.get("status") == "complete"
    failed = raw.get("status") == "failed"
    if style == "legacy":
        failed = failed or raw.get("status_code", 0) != 908
        ended = False
        children = raw.get("commands") if isinstance(raw.get("commands"), list) else []
        for child in children:
            if not isinstance(child, dict):
                continue
            if command_id is None or str(child.get("id")) == str(command_id):
                if child.get("state_condition") not in ("new", "running"):
                    ended = True
        if complete and not children:
            ended = True
    else:
        ended = complete
    return CommandStatus(complete, bool(failed), ended or bool(failed), raw)


@dataclass(frozen=True)
class LiveTicket:
    """Blink's answer to a live-view request. `server` and `token` are secrets."""

    camera_key: str
    network_id: int
    command_id: int | None
    server: str = field(repr=False)
    token: str = field(repr=False, default="")
    polling_interval_s: float = 15.0
    duration_s: int | None = None
    extended_duration_s: int | None = None
    session_type: str | None = None
    raw: dict = field(repr=False, default_factory=dict)

    @property
    def scheme(self) -> str:
        return self.server.split("://", 1)[0] if "://" in self.server else ""

    @property
    def serial_in_url(self) -> str:
        """B28: the serial the relay expects is the one in its own address."""
        path = self.server.split("://", 1)[-1].split("?", 1)[0]
        if "__IMDS_" in path:
            return path.split("__IMDS_", 1)[1].split("/", 1)[0]
        return ""


@dataclass
class SnapshotResult:
    outcome: str  # new_image | reference_unchanged | image_unavailable
    reference_changed: bool
    rereads: int
    command_id_present: bool
    image: bytes | None = field(repr=False, default=None)
    t_request_s: float | None = None
    t_command_s: float | None = None
    t_reference_s: float | None = None
    t_total_s: float | None = None

    @property
    def ok(self) -> bool:
        return self.outcome == "new_image"


class Relay(ABC):
    """One connection to Blink's live-view relay, made with a library's own code."""

    tls_verified: bool = False
    error: str | None = None  # fixed wording only, set when the stream ends badly
    diagnostics: dict[str, Any]

    @abstractmethod
    async def open(self) -> None: ...

    @abstractmethod
    def chunks(self) -> AsyncIterator[bytes]:
        """MPEG-TS bytes until the relay closes or the library gives up."""

    @abstractmethod
    async def send_stop(self) -> bool:
        """Send the STOP frame (B22). True when it was written."""

    @abstractmethod
    async def close(self) -> None: ...


class BlinkAccess(ABC):
    """Technical approach 5.5, one method per row of its table."""

    name: ClassVar[str]
    library: ClassVar[str]  # shown in results, e.g. "blinkpy 0.25.9 + local patches"
    command_status_style: ClassVar[str] = "app"  # see read_command_status

    def __init__(self) -> None:
        self.gate = rules.CommandGate()
        self._clock = time.monotonic
        self._sleep = asyncio.sleep

    # ------------------------------------------------------------- sign-in (B1)
    @abstractmethod
    def login_start(self) -> str:
        """Return the address of Blink's own sign-in page. No network traffic."""

    @abstractmethod
    async def login_complete(self, callback_url: str) -> None:
        """Exchange the pasted callback for tokens, once, and save them.

        Raises VerificationNeeded when Blink then asks for a PIN; the tokens are
        already saved at that point.
        """

    @abstractmethod
    def login_expected_state(self) -> tuple[str, str]:
        """(redirect prefix, state) of the pending sign-in, for a local shape check."""

    async def verification_send(self, kind: str) -> None:
        raise NotInThisSpike(f"{self.name}: no PIN verification support")

    async def verification_submit(self, kind: str, pin: str) -> None:
        raise NotInThisSpike(f"{self.name}: no PIN verification support")

    async def verification_check(self) -> None:
        """Raise VerificationNeeded if Blink still wants a PIN. One read."""
        raise NotInThisSpike(f"{self.name}: no PIN verification support")

    # ------------------------------------------------------- tokens (B3, B4, B5)
    @abstractmethod
    async def refresh(self) -> None:
        """Refresh the access token under a lock and save. Never signs in."""

    @abstractmethod
    def session_summary(self) -> dict[str, Any]:
        """Non-secret facts about the saved session (present, expiry, profile)."""

    # ------------------------------------------------------------------- reads
    @abstractmethod
    async def home(self) -> Home:
        """Exactly one home-screen read."""

    async def camera_config(self, camera: Camera) -> dict | None:
        """Optional per-camera status read, where the library has one. GET only."""
        return None

    # ---------------------------------------------------------------- commands
    @abstractmethod
    async def _snapshot_request(self, camera: Camera) -> CommandRef | None: ...

    @abstractmethod
    async def _thumbnail_bytes(self, camera: Camera) -> bytes | None:
        """Download the camera's current thumbnail; None when Blink has none yet."""

    @abstractmethod
    async def _command_status_raw(self, network_id: int, command_id: int) -> Any: ...

    @abstractmethod
    async def _command_done(self, network_id: int, command_id: int) -> None: ...

    @abstractmethod
    async def _live_start(self, camera: Camera) -> LiveTicket: ...

    @abstractmethod
    async def _storage_get(self, module: SyncModule, leaf: str) -> dict: ...

    @abstractmethod
    async def _storage_post(self, module: SyncModule, leaf: str) -> dict: ...

    @abstractmethod
    def open_relay(self, ticket: LiveTicket, camera: Camera, token_mode: str) -> Relay:
        """The library's relay client for this ticket. token_mode: 'real' or 'empty'."""

    async def command_status(self, network_id: int, command_id: int) -> CommandStatus:
        return read_command_status(
            await self._command_status_raw(network_id, command_id),
            command_id,
            style=self.command_status_style,
        )

    async def command_done(self, network_id: int, command_id: int) -> None:
        async with self.gate.slot():
            await self._command_done(network_id, command_id)

    async def wait_command(self, ref: CommandRef) -> CommandStatus:
        """B9: poll in 1 s steps, give up at 90 s."""
        deadline = self._clock() + rules.COMMAND_POLL_CAP_S
        while True:
            status = await self.command_status(ref.network_id, ref.command_id)
            if status.failed:
                raise CommandFailed("Blink reports that the command failed")
            if status.complete:
                return status
            if self._clock() >= deadline:
                raise CommandTimeout(
                    f"command not complete after {rules.COMMAND_POLL_CAP_S:.0f} s"
                )
            await self._sleep(rules.COMMAND_POLL_STEP_S)

    async def snapshot(self, camera: Camera) -> SnapshotResult:
        """B12: request, wait, re-read until the thumbnail reference changes.

        `camera` must come from a home() read made just before; its `thumbnail`
        is the reference to beat. A reference that never changes is reported as
        such and is not passed off as a new picture.
        """
        if not camera.online:
            raise SpikeError("Blink lists this camera as offline; no snapshot requested")
        before = camera.thumbnail
        started = self._clock()
        async with self.gate.slot():
            ref = await self._snapshot_request(camera)
        t_request = self._clock() - started
        t_command = None
        if ref is not None:
            await self.wait_command(ref)
            t_command = self._clock() - started

        rereads = 0
        changed = False
        t_reference = None
        current = camera
        image: bytes | None = None
        for attempt in range(rules.SNAPSHOT_REREADS):
            rereads += 1
            home = await self.home()
            found = [c for c in home.cameras if c.key == camera.key]
            if not found:
                raise SpikeError("the camera disappeared from the home screen")
            current = found[0]
            if current.thumbnail and current.thumbnail != before:
                if not changed:
                    changed = True
                    t_reference = self._clock() - started
                candidate = await self._thumbnail_bytes(current)
                if candidate and candidate.startswith(b"\xff\xd8"):
                    image = candidate
                    break
            if attempt < rules.SNAPSHOT_REREADS - 1:
                await self._sleep(rules.SNAPSHOT_REREAD_GAP_S)

        result = SnapshotResult(
            outcome="new_image" if image else (
                "image_unavailable" if changed else "reference_unchanged"
            ),
            reference_changed=changed,
            rereads=rereads,
            command_id_present=ref is not None,
            image=image,
            t_request_s=t_request,
            t_command_s=t_command,
            t_reference_s=t_reference,
            t_total_s=self._clock() - started,
        )
        if not changed:
            # Not a success. The current picture is fetched once (a plain GET, no
            # camera wake-up) so a person can judge whether Blink reuses references.
            leftover = await self._thumbnail_bytes(current)
            if leftover and leftover.startswith(b"\xff\xd8"):
                result.image = leftover
        return result

    async def live_start(self, camera: Camera, intent: str = "liveview") -> LiveTicket:
        if intent != "liveview":
            # Neither library can ask for "extended_liveview"; that is the hub's
            # "Continue" path (5.6) and is written with the live-session manager.
            raise NotInThisSpike(f"live-view intent '{intent}'")
        if not camera.online:
            raise SpikeError("Blink lists this camera as offline; no live view requested")
        async with self.gate.slot():
            return await self._live_start(camera)

    # ----------------------------------------------- Blink's storage calls (H3)
    async def storage_status(self, module: SyncModule) -> dict:
        """GET .../local_storage/status. Read-only."""
        return await self._storage_get(module, "status")

    async def storage_eject(self, module: SyncModule) -> CommandRef | None:
        async with self.gate.slot():
            reply = await self._storage_post(module, "eject")
        return _command_ref(reply, module.network_id)

    async def storage_mount(self, module: SyncModule) -> CommandRef | None:
        async with self.gate.slot():
            reply = await self._storage_post(module, "mount")
        return _command_ref(reply, module.network_id)

    # ------------------------------------------------------ later spikes (5.5)
    async def arm(self, network_id: int, on: bool) -> None:
        raise NotInThisSpike("arm/disarm with 409 handling (B8) belongs to milestone M2")

    async def push_register(self, key: str) -> None:
        raise NotInThisSpike(
            "push registration is spike H4 and needs the owner's consent (5.8)"
        )

    @abstractmethod
    async def close(self) -> None: ...


def _command_ref(reply: Any, network_id: int) -> CommandRef | None:
    if not isinstance(reply, dict):
        return None
    ident = reply.get("id", reply.get("command_id"))
    try:
        return CommandRef(int(reply.get("network_id") or network_id), int(ident))
    except (TypeError, ValueError):
        return None


def command_ref(reply: Any, network_id: int) -> CommandRef | None:
    """Public form of the reply reader, for backends."""
    return _command_ref(reply, network_id)
