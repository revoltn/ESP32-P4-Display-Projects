"""Blink access: the one interface the rest of the hub calls (technical approach 5.5, FR-HUB-12).

This file holds the interface and a "not configured" implementation only. The real client is
``blink_cloud.CloudBlink``; hub.py picks it unless ``BLINK_HUB_BLINK_ENABLED=false``.

Rules an implementation must keep (they are part of the interface, not of any one client):

- retries only for reads (B6); commands serialised per account, at least 300 ms apart (B7);
- never a full sign-in on its own (B5): when the session is lost the state becomes
  ``needs_login`` and stays there until a user signs in through the web app;
- status reads every 60-300 s with back-off, and none during a live view (B10, B11);
- no background reads of the Sync Module's clip list (B15);
- tokens stored owner-readable only in the private data folder and never logged; the password is
  never stored.
"""

from __future__ import annotations

from abc import ABC, abstractmethod
from collections.abc import AsyncIterator
from typing import Any, Literal

BlinkState = Literal["ok", "needs_login", "unreachable", "not_configured"]


class BlinkUnavailable(Exception):
    """The call cannot be served now. ``reason`` is a short word a UI can map to plain text."""

    def __init__(self, reason: str, detail: str = "") -> None:
        super().__init__(detail or reason)
        self.reason = reason


class LiveUpstream(ABC):
    """One open Blink live view (technical approach 5.6): MPEG-TS from Blink's relay.

    ``live.py`` owns it: it reads ``packets()``, watches ``ended()``, and always calls ``close()``.
    """

    network: str  # the Blink network, i.e. one Sync Module: one live view at a time per network (B19)

    @abstractmethod
    def packets(self) -> AsyncIterator[bytes]:
        """MPEG-TS bytes as they arrive. Raises BlinkUnavailable when the relay fails or ends."""

    @abstractmethod
    async def ended(self) -> str:
        """Returns (a reason word) when Blink ends the live-view command on its side."""

    @abstractmethod
    async def close(self) -> None:
        """Teardown (B22): STOP frame, 0.3 s, close, mark the command done. Never raises; idempotent."""

    # ---- talk (experimental, technical approach 5.7): a client without it keeps these defaults ----

    async def talk_start(self, wait_s: float) -> bytes | None:
        """Ask the camera to take audio; returns the first 0x0C or 0x18 message that arrives after the
        request (its first 16 bytes), or None if none came in ``wait_s``."""
        raise BlinkUnavailable("talk_unavailable", "talking to this camera is not available")

    async def talk_send(self, adts_frame: bytes) -> None:
        """One AAC-LC ADTS frame to the camera's speaker (blinkpy PR #1303's numbering)."""
        raise BlinkUnavailable("talk_unavailable", "talking to this camera is not available")

    async def talk_raw(self, message: bytes) -> None:
        """One whole relay message built by talk.py (its uplink variants): type, sequence, length, payload."""
        raise BlinkUnavailable("talk_unavailable", "talking to this camera is not available")

    async def talk_stop(self) -> None:
        """Tell the camera audio is no longer coming. Never raises."""

    def talk_observed(self, after: int) -> tuple[int, list[tuple[float, int, bytes]]]:
        """Control messages from the relay: (how many so far, those after number ``after`` as
        (monotonic time, type, first 16 bytes)). Still answers after the live view closed."""
        return 0, []

    def talk_diagnostics(self) -> dict[str, Any]:
        """Anything worth one log line when talk ends (message types seen, frames sent)."""
        return {}


class BlinkClient(ABC):
    """Everything the hub asks of Blink's cloud."""

    @property
    @abstractmethod
    def state(self) -> BlinkState: ...

    @property
    def caps(self) -> dict[str, bool]:
        """What the hub may offer to clients right now."""
        return {"snapshot": False, "live": False, "talk": False, "arm": False}

    def describe(self) -> dict[str, Any]:
        """For the system page: state plus anything worth showing (never tokens)."""
        return {"state": self.state, "caps": self.caps}

    async def start(self) -> None:
        """Called once when the hub starts. Resume a saved session; never sign in."""

    async def stop(self) -> None:
        """Called once when the hub stops."""

    # ---- sign-in (B1) ---------------------------------------------------------------------------

    @abstractmethod
    async def login_start(self) -> dict[str, Any]:
        """Begin the hosted-page sign-in. Returns what the web app needs to send the user there."""

    @abstractmethod
    async def login_complete(self, callback_url: str) -> None:
        """Finish the sign-in with the address the hosted page redirected to."""

    @abstractmethod
    async def refresh(self) -> None:
        """Refresh the token under a lock and save it (B3, B4)."""

    async def verification_send(self) -> None:
        """Ask Blink to send the PIN it wants after a sign-in (text message or e-mail)."""
        raise BlinkUnavailable("blink_not_configured", "this hub has no Blink client installed")

    async def verification_submit(self, pin: str) -> None:
        """Give Blink the PIN it sent."""
        raise BlinkUnavailable("blink_not_configured", "this hub has no Blink client installed")

    async def logout(self) -> None:
        """Forget the saved session on this hub."""
        raise BlinkUnavailable("blink_not_configured", "this hub has no Blink client installed")

    def cameras(self) -> list[Any]:
        """The devices from the last home-screen read (BlinkCamera), or none."""
        return []

    def poke(self) -> None:
        """Read the status now instead of at the next interval."""

    def bind(self, on_state: Any = None, on_cameras: Any = None) -> None:
        """The hub's callbacks: state changes, and each new camera list."""

    # ---- reads ----------------------------------------------------------------------------------

    @abstractmethod
    async def home(self) -> dict[str, Any]:
        """One home-screen read: cameras, doorbells, sync modules, armed state."""

    @abstractmethod
    async def storage_status(self, sync_module: str) -> dict[str, Any]:
        """Blink's own view of the USB drive (spike H3)."""

    @abstractmethod
    async def command_status(self, network: str, command_id: str) -> dict[str, Any]: ...

    # ---- commands (serialised, rate-limited) ------------------------------------------------------

    @abstractmethod
    async def snapshot(self, camera: str) -> bytes:
        """Ask for a new thumbnail, wait until its reference changes, return the JPEG (B12)."""

    @abstractmethod
    async def arm(self, network: str, on: bool) -> None:
        """Arm or disarm, handling the "busy" answer (B8)."""

    async def live_open(self, camera: str) -> LiveUpstream:
        """Ask Blink for a live view of ``camera`` (its Blink name or key) and connect to the relay.

        Rules (5.6): commands serialised (B7); the relay serial comes from the relay address (B28);
        the live-view token first (B27); no status reads while a live view is open (B11).
        """
        raise BlinkUnavailable("not_yet", "this Blink client has no live view")

    @abstractmethod
    async def storage_eject(self, sync_module: str) -> None: ...

    @abstractmethod
    async def storage_mount(self, sync_module: str) -> None: ...

    async def push_register(self, token: str, source: str = "auto") -> dict[str, Any]:
        """Bind the hub's own push token to its Blink sign-in (spike H4; only while both push switches are on).

        ``source`` picks which Blink client id is used: ``auto`` (the home screen's header when it has a
        conservative form, else the account's), ``header`` or ``account``. Returns ``{"source": ...}``; a
        failure is a BlinkUnavailable whose reason says why (``not_allowed``, ``no_client_id``, ...).
        """
        raise BlinkUnavailable("not_allowed", "push is not available")

    async def push_acknowledge(self, receipt: dict[str, Any], source: str = "auto") -> None:
        """Answer a push that asked for a receipt (spike H4)."""
        raise BlinkUnavailable("not_allowed", "push is not available")

    def push_context(self) -> dict[str, Any]:
        """What push needs to know about the sign-in: ``account_id``, ``tier`` and the shapes (never values) of the client ids."""
        return {}


class NotConfiguredBlink(BlinkClient):
    """The hub without a Blink client. Clip archiving, stills and events need none (FR-HUB-02)."""

    @property
    def state(self) -> BlinkState:
        return "not_configured"

    @staticmethod
    def _no() -> BlinkUnavailable:
        return BlinkUnavailable("blink_not_configured", "this hub has no Blink client installed")

    async def login_start(self) -> dict[str, Any]:
        raise self._no()

    async def login_complete(self, callback_url: str) -> None:
        raise self._no()

    async def refresh(self) -> None:
        raise self._no()

    async def home(self) -> dict[str, Any]:
        raise self._no()

    async def storage_status(self, sync_module: str) -> dict[str, Any]:
        raise self._no()

    async def command_status(self, network: str, command_id: str) -> dict[str, Any]:
        raise self._no()

    async def snapshot(self, camera: str) -> bytes:
        raise self._no()

    async def arm(self, network: str, on: bool) -> None:
        raise self._no()

    async def live_open(self, camera: str) -> LiveUpstream:
        raise self._no()

    async def storage_eject(self, sync_module: str) -> None:
        raise self._no()

    async def storage_mount(self, sync_module: str) -> None:
        raise self._no()

    async def push_register(self, token: str, source: str = "auto") -> dict[str, Any]:
        raise self._no()

    async def push_acknowledge(self, receipt: dict[str, Any], source: str = "auto") -> None:
        raise self._no()
