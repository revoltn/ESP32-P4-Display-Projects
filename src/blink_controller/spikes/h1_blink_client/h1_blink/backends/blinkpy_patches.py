"""Local patches for blinkpy 0.25.9. Nothing in site-packages is edited.

blinkpy is MIT, Copyright (c) 2017 Kevin Fronczak (https://github.com/fronzbot/blinkpy).
Code below that is adapted from blinkpy or from its open pull requests says so.

What is patched, and how:

P1  No automatic sign-in (rule B5).                         monkey-patch + subclass
    blinkpy's Auth.startup() falls back to a full e-mail/password sign-in when a
    token refresh fails, and Auth.query() can reach the same code. Six functions
    in blinkpy.api that perform the scripted sign-in are replaced by one that
    raises; SpikeAuth overrides the Auth methods that call them.

P2  Token refresh (rules B3, B4).                           subclass
    Replaces Auth.refresh_tokens(): one refresh at a time under a lock, with the
    same OAuth client that signed in (blinkpy refreshes in-session with a
    different, older client and needs the user name for it), saved after every
    refresh, and on HTTP 401 one refresh and one retry. A refused refresh raises
    NeedsLogin. It never signs in.

P3  Hosted-page sign-in and region lookup (rule B1).        subclass
    Token exchange for the callback produced by hosted_login.py, then the
    account's region. blinkpy asks only the "prod" host; an account in another
    region is answered 406 there, so the app's four start hosts are tried in
    order, moving on only after a 406.

P4  Pull request 1309: real live-view token.                subclass
    https://github.com/fronzbot/blinkpy/pull/1309 (open, unreviewed). The relay
    auth header carried 64 zero bytes where the app sends `liveview_token`.

P5  Pull request 1303, the resync part only.                subclass
    https://github.com/fronzbot/blinkpy/pull/1303 (open, conflicts). Video
    payloads do not always start on a 188-byte MPEG-TS packet boundary;
    released blinkpy drops every payload that does not start with 0x47. The
    talk half of that pull request (spike H2) is not carried.
    The same override also carries a fix that is on blinkpy's `dev` branch
    (2687c91) but not in 0.25.9: frame headers and payloads are read with
    readexactly(). Released recv() uses read(n), which may return fewer bytes
    when a frame arrives in several TCP segments; it then ends the stream.

P6  Live-view request must not wait for its command.        monkey-patch, scoped
    Applied in blinkpy_backend.py around the one call, and explained there.

Not patched, and reported as weak points instead: the relay connection does not
verify the server certificate; REST calls return error bodies as if they were
results; there is no retry anywhere.
"""

from __future__ import annotations

import asyncio
import importlib.metadata
import re
import ssl
import time
from collections.abc import Callable
from typing import Any
from urllib.parse import urlencode, urljoin

import aiohttp
from blinkpy import api as bp_api
from blinkpy.auth import Auth, UnauthorizedError
from blinkpy.helpers import constants as bp_const
from blinkpy.livestream import BlinkLiveStream

from ..interface import AutomaticLoginForbidden, NeedsLogin, SpikeError
from .hosted_login import ANDROID, OAuthProfile

PINNED_BLINKPY = "0.25.9"
_installed = importlib.metadata.version("blinkpy")
if _installed != PINNED_BLINKPY:
    raise ImportError(
        f"these patches are written against blinkpy {PINNED_BLINKPY}; found {_installed}. "
        "Re-read blinkpy's auth.py and livestream.py before changing the pin."
    )

# The app's start hosts, in the order the Android app tries them (madmachinations
# client.py initialize(); homebridge-blink-cameras-new-api urls.ts).
BOOTSTRAP_TIERS = ("prod", "prde", "prsg", "a001")
# Same shape as the Android app's own User-Agent (madmachinations auth.py).
ANDROID_USER_AGENT = "Blink/57.1 (samsung SM-G998B; Android 14)"
MAX_RELAY_FRAME = 1024 * 1024
TS_PACKET_SIZE = 188


# --------------------------------------------------------------------------- P1
_SCRIPTED_SIGN_IN = (
    "request_login",
    "oauth_authorize_request",
    "oauth_get_signin_page",
    "oauth_signin",
    "oauth_verify_2fa",
    "oauth_get_authorization_code",
)


async def _scripted_sign_in_forbidden(*args: Any, **kwargs: Any) -> None:
    raise AutomaticLoginForbidden(
        "blinkpy tried to sign in by itself; that is never allowed here (B5)"
    )


def apply_guards() -> tuple[str, ...]:
    """Replace blinkpy's scripted sign-in functions. Safe to call repeatedly."""
    for name in _SCRIPTED_SIGN_IN:
        if not hasattr(bp_api, name):
            raise ImportError(f"blinkpy.api.{name} is missing; the guard list is stale")
        setattr(bp_api, name, _scripted_sign_in_forbidden)
    return _SCRIPTED_SIGN_IN


apply_guards()


# ---------------------------------------------------------------------- P2, P3
def _oauth_error(body: Any) -> str:
    """The short OAuth error category (e.g. invalid_grant), never free text."""
    value = body.get("error") if isinstance(body, dict) else None
    return value if isinstance(value, str) and re.fullmatch(r"[a-z_]{1,40}", value) else ""


class SpikeAuth(Auth):
    """blinkpy's Auth with patches P1 to P3."""

    def __init__(
        self,
        state: dict,
        session,
        *,
        profile: OAuthProfile = ANDROID,
        on_tokens: Callable[[], None] | None = None,
        last_status: Callable[[str], Any] | None = None,
    ) -> None:
        super().__init__(login_data=dict(state), no_prompt=True, session=session)
        self.profile = profile
        self._on_tokens = on_tokens or (lambda: None)
        self._last_status = last_status or (lambda fragment: None)
        self._refresh_lock = asyncio.Lock()
        self.refreshes = 0
        self.token_url = bp_const.OAUTH_TOKEN_URL
        self.tier_url: Callable[[str], str] = (
            lambda tier: f"https://rest-{tier}.{bp_const.BLINK_URL}/api/v1/users/tier_info"
        )

    # -- what goes into the token file: no user name, no password, ever
    def export_state(self) -> dict:
        return {
            "oauth_profile": self.profile.name,
            "hardware_id": self.hardware_id,
            "token": self.token,
            "refresh_token": self.refresh_token,
            "expires_in": self.expires_in,
            "expiration_date": self.expiration_date,
            "host": self.host,
            "region_id": self.region_id,
            "account_id": self.account_id,
            "client_id": self.client_id,
            "user_id": self.user_id,
        }

    # -- P1: the Auth methods that lead to a scripted sign-in
    def validate_login(self) -> None:
        """blinkpy prompts for user name and password here. Never."""

    async def startup(self) -> None:
        raise AutomaticLoginForbidden("Auth.startup() signs in by itself; not used here (B5)")

    async def login(self, *args: Any, **kwargs: Any) -> None:
        raise AutomaticLoginForbidden("Auth.login() posts the password; not used here (B5)")

    async def _oauth_login_flow(self) -> None:
        raise AutomaticLoginForbidden("scripted OAuth sign-in is not used here (B5)")

    async def complete_2fa_login(self, twofa_code: str) -> None:
        raise AutomaticLoginForbidden("scripted two-factor sign-in is not used here (B5)")

    # -- P2: refresh
    def _apply_tokens(self, data: dict) -> None:
        if not isinstance(data.get("access_token"), str) or not data["access_token"]:
            raise SpikeError("the token service answered without an access token")
        self.token = data["access_token"]
        # The refresh token rotates; keep the old one only if none came back.
        self.refresh_token = data.get("refresh_token") or self.refresh_token
        if not self.refresh_token:
            raise SpikeError("the token service answered without a refresh token")
        try:
            lifetime = float(data.get("expires_in", 3600))
        except (TypeError, ValueError):
            lifetime = 3600.0
        self.expires_in = lifetime
        self.expiration_date = time.time() + lifetime
        self._on_tokens()  # B4: on disk before anything else uses them

    async def _token_post(self, form: dict[str, str]) -> dict:
        """One POST to the token endpoint. Never repeated."""
        try:
            response = await self.session.post(
                self.token_url,
                data=urlencode(form),
                headers={
                    "Content-Type": "application/x-www-form-urlencoded",
                    "Accept": "application/json",
                    "User-Agent": ANDROID_USER_AGENT,
                },
                allow_redirects=False,
                timeout=aiohttp.ClientTimeout(total=30),
            )
            status = response.status
            try:
                body = await response.json(content_type=None)
            except ValueError:
                body = None
            response.release()
        except (aiohttp.ClientError, OSError, asyncio.TimeoutError) as error:
            raise SpikeError(
                f"Blink's token service could not be reached ({type(error).__name__})"
            ) from None
        if status in (400, 401, 403):
            category = _oauth_error(body)
            raise NeedsLogin(
                f"Blink's token service refused (HTTP {status}"
                + (f", {category}" if category else "")
                + ")"
            )
        if status != 200 or not isinstance(body, dict):
            raise SpikeError(f"Blink's token service answered HTTP {status}")
        return body

    async def refresh_tokens(
        self, refresh: bool = False, *, force: bool = False, rejected: str | None = None
    ) -> bool:
        if not refresh:
            raise AutomaticLoginForbidden(
                "refresh_tokens(refresh=False) is a full sign-in in blinkpy (B5)"
            )
        async with self._refresh_lock:
            if rejected is not None and self.token != rejected:
                return True  # another task already replaced the rejected token
            if not force and not self.need_refresh():
                return True  # another task refreshed while we waited for the lock
            if not self.refresh_token:
                raise NeedsLogin("no refresh token is saved")
            if self.profile.name == "ios":
                # blinkpy's own refresh call, unmodified. It hides the status.
                data = await bp_api.oauth_refresh_token(
                    self, self.refresh_token, self.hardware_id
                )
                if not data:
                    status = self._last_status("/oauth/token")
                    if status in (400, 401, 403):
                        raise NeedsLogin(f"Blink's token service refused (HTTP {status})")
                    raise SpikeError(f"Blink's token service answered HTTP {status}")
            else:
                # The Android app's refresh form: these four fields.
                data = await self._token_post(
                    {
                        "refresh_token": self.refresh_token,
                        "grant_type": "refresh_token",
                        "client_id": self.profile.client_id,
                        "scope": bp_const.OAUTH_SCOPE,
                    }
                )
            self._apply_tokens(data)
            self.refreshes += 1
        return True

    async def query(
        self,
        url=None,
        data=None,
        headers=None,
        reqtype="get",
        stream=False,
        json_resp=True,
        is_retry=False,
        timeout=bp_const.TIMEOUT,
        skip_refresh_check=False,
    ):
        """blinkpy's query, plus B3: on 401, one refresh and one retry.

        A 401 means the request was refused before it did anything, so repeating
        it once with a fresh token is safe for a POST as well.
        """
        if self.token is None:
            raise NeedsLogin("no session is saved")
        sent_token = self.token
        try:
            result = await super().query(
                url=url, data=data, headers=headers, reqtype=reqtype, stream=stream,
                json_resp=json_resp, is_retry=is_retry, timeout=timeout,
                skip_refresh_check=skip_refresh_check,
            )
            refused = (not json_resp) and getattr(result, "status", None) == 401
        except UnauthorizedError:
            result, refused = None, True
        if not refused:
            return result
        if is_retry or skip_refresh_check:
            raise NeedsLogin("Blink refused the session (HTTP 401) after a token refresh")
        await self.refresh_tokens(refresh=True, force=True, rejected=sent_token)
        if headers and "Authorization" in headers:
            headers = {**headers, "Authorization": f"Bearer {self.token}"}
        return await self.query(
            url=url, data=data, headers=headers, reqtype=reqtype, stream=stream,
            json_resp=json_resp, is_retry=True, timeout=timeout,
            skip_refresh_check=skip_refresh_check,
        )

    # -- P3: sign-in completion
    async def exchange_code(self, code: str, verifier: str) -> None:
        """Trade the authorization code for tokens. One request."""
        if self.profile.name == "ios":
            # blinkpy's own exchange call, unmodified.
            data = await bp_api.oauth_exchange_code_for_token(
                self, code, verifier, self.hardware_id
            )
            if not data:
                status = self._last_status("/oauth/token")
                raise NeedsLogin(f"Blink's token service refused the code (HTTP {status})")
        else:
            # The Android app's exchange form: exactly these five fields
            # (homebridge-blink-cameras-new-api, docs/blink_api_dossier.md,
            # "Blink Android 57.1 Hosted OAuth Trace").
            data = await self._token_post(
                {
                    "grant_type": "authorization_code",
                    "redirect_uri": self.profile.redirect_uri,
                    "code": code,
                    "code_verifier": verifier,
                    "client_id": self.profile.client_id,
                }
            )
        self._apply_tokens(data)

    async def discover_region(self) -> str:
        """Find the account's REST host with blinkpy's own tier call. GETs only."""
        for tier in BOOTSTRAP_TIERS:
            info = await self.get_tier_info(self.tier_url(tier))
            if (
                isinstance(info, dict)
                and isinstance(info.get("tier"), str)
                and re.fullmatch(r"[a-z0-9]{4}", info["tier"])
                and info.get("account_id") is not None
            ):
                self.tier_info = info
                self.extract_tier_info()
                self._on_tokens()
                return tier
            status = self._last_status("/users/tier_info")
            if status != 406:
                raise SpikeError(f"region lookup on the '{tier}' host answered HTTP {status}")
        raise SpikeError("none of Blink's start hosts accepted the region lookup")


# --------------------------------------------------------------------------- P5
def resync_ts_packets(buffer: bytearray) -> tuple[bytes, int]:
    """Take every complete, sync-aligned 188-byte MPEG-TS packet out of `buffer`.

    Adapted from `_resync_ts_packets` in blinkpy pull request 1303. A packet is
    accepted at an offset when it starts with 0x47 and, if the buffer reaches
    that far, the byte one packet later is 0x47 too. Returns the packets and the
    number of bytes skipped to regain sync; a trailing partial packet stays in
    the buffer for the next payload.
    """
    packets = bytearray()
    skipped = 0
    index = 0
    size = len(buffer)
    while index + TS_PACKET_SIZE <= size:
        if buffer[index] != 0x47 or (
            index + TS_PACKET_SIZE * 2 <= size and buffer[index + TS_PACKET_SIZE] != 0x47
        ):
            index += 1
            skipped += 1
            continue
        packets.extend(buffer[index : index + TS_PACKET_SIZE])
        index += TS_PACKET_SIZE
    del buffer[:index]
    return bytes(packets), skipped


# ----------------------------------------------------------------------- P4, P5
class PatchedBlinkLiveStream(BlinkLiveStream):
    """blinkpy's relay client with the real token (P4) and MPEG-TS resync (P5)."""

    def __init__(self, camera, response: dict, *, token_mode: str = "real") -> None:
        # Pull request 1309 also reads the camelCase spellings.
        normal = dict(response)
        normal.setdefault("command_id", response.get("commandId"))
        normal.setdefault(
            "polling_interval", response.get("pollingIntervalInSeconds", 1)
        )
        super().__init__(camera, normal)
        self.liveview_token = (
            (
                response.get("liveview_token")
                or response.get("liveViewToken")
                or response.get("token")
            )
            if token_mode == "real"
            else None
        )
        self._ts_buffer = bytearray()
        self.msgtype_counts: dict[int, int] = {}
        self.resync_skipped_bytes = 0
        self.recv_error: str | None = None

    def get_auth_header(self) -> bytearray:
        """P4. Released code leaves bytes 34..97 zero; the token goes there,
        cut or zero-padded to 64 bytes, exactly as pull request 1309 does."""
        header = super().get_auth_header()
        if len(header) != 122 or header[30:34] != (64).to_bytes(4, "big"):
            raise SpikeError("blinkpy's relay auth header no longer has the known layout")
        token = (self.liveview_token or "").encode("utf-8")[:64]
        header[34:98] = token.ljust(64, b"\x00")
        return header

    async def recv(self) -> None:
        """blinkpy's recv() with P5 and dev's readexactly() reads. Also bounds the
        frame size and counts frame types, which the released code does not."""
        try:
            while not self.target_reader.at_eof():
                try:
                    header = await self.target_reader.readexactly(9)
                except asyncio.IncompleteReadError:
                    break
                msgtype = header[0]
                payload_length = int.from_bytes(header[5:9], byteorder="big")
                self.msgtype_counts[msgtype] = self.msgtype_counts.get(msgtype, 0) + 1
                if payload_length <= 0:
                    continue
                if payload_length > MAX_RELAY_FRAME:
                    self.recv_error = "relay frame larger than 1 MiB; framing lost"
                    break
                try:
                    data = await self.target_reader.readexactly(payload_length)
                except asyncio.IncompleteReadError:
                    break
                if msgtype != 0x00:
                    continue
                self._ts_buffer.extend(data)
                packets, skipped = resync_ts_packets(self._ts_buffer)
                self.resync_skipped_bytes += skipped
                if not packets:
                    continue
                for writer in self.clients:
                    if not writer.is_closing():
                        writer.write(packets)
                        await writer.drain()
                await asyncio.sleep(0)
        except ssl.SSLError as error:
            if error.reason != "APPLICATION_DATA_AFTER_CLOSE_NOTIFY":
                self.recv_error = "TLS error while receiving"
        except (OSError, asyncio.IncompleteReadError) as error:
            self.recv_error = type(error).__name__
        finally:
            if self.target_writer is not None:
                self.target_writer.close()


# ------------------------------------------------------------------- thumbnails
def thumbnail_url(
    base_url: str,
    account_id: Any,
    network_id: Any,
    product_type: str | None,
    camera_id: Any,
    reference: str | None,
) -> str | None:
    """Where a thumbnail reference points. Adapted from blinkpy camera.py
    update_images(), which builds this address while also downloading things."""
    if not reference:
        return None
    if str(reference).isdigit():
        path = (
            f"/api/v3/media/accounts/{account_id}/networks/{network_id}/"
            f"{product_type}/{camera_id}/thumbnail/thumbnail.jpg?ts={reference}&ext="
        )
    elif str(reference).endswith("&ext="):
        path = str(reference)
    else:
        path = f"{reference}.jpg"
    return urljoin(base_url, path)
