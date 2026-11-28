"""Hosted-page sign-in (rule B1) for the blinkpy backend.

blinkpy 0.25.9 signs in by posting the e-mail address and password to Blink's
sign-in form itself. That call has answered 401 since 2026-10-14 (blinkpy issue
1329), it needs the password, and it is exactly what rule B5 forbids a program
to repeat. So the blinkpy backend does not use it. Instead a person signs in on
Blink's own page in a browser and pastes back the address the browser lands on.
This module builds that page address and checks the pasted callback. It does no
network traffic; the token exchange is in blinkpy_patches.py.

Two profiles:

android  The official Android app's sign-in. The callback is an https address,
         so a desktop browser shows it in the address bar. Parameter set as in
         madmachinations' auth.py and homebridge-blink-cameras-new-api's
         oauth-profile.ts (both MIT), which agree with each other.
ios      blinkpy's own constants (client "ios", an app-scheme callback). A
         browser cannot open that callback, so the address has to be copied
         from the browser's developer tools. Kept as a fallback only.

PKCE comes from blinkpy's own helper. The callback checks are in callback.py; a
pending sign-in is single use and lasts 15 minutes.
"""

from __future__ import annotations

import secrets
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from urllib.parse import urlencode

from blinkpy.helpers import constants as bp_const
from blinkpy.helpers.pkce import generate_pkce_pair

from ..callback import check_callback
from ..interface import SpikeError

LOGIN_WINDOW_S = 900  # B1: 15-minute window


@dataclass(frozen=True)
class OAuthProfile:
    name: str
    client_id: str
    redirect_uri: str
    authorize_extra: dict[str, str] = field(default_factory=dict)


ANDROID = OAuthProfile(
    name="android",
    client_id="android",
    redirect_uri="https://applinks.blink.com/signin/callback",
    authorize_extra={
        "prompt": "login",
        "app_brand": "blink",
        "app_version": "Version 57.1",
        # Shown in the Blink app's list of signed-in devices; says nothing about
        # the owner or the machine.
        "device_brand": "Python",
        "device_model": "H1 spike",
        "device_os_version": "Android 14",
        "dark_mode": "false",
    },
)
IOS = OAuthProfile(
    name="ios",
    client_id=bp_const.OAUTH_V2_CLIENT_ID,
    redirect_uri=bp_const.OAUTH_REDIRECT_URI,
    # As blinkpy's api.oauth_authorize_request sends them.
    authorize_extra={
        "app_brand": "blink",
        "app_version": "50.1",
        "device_brand": "Apple",
        "device_model": "iPhone16,1",
        "device_os_version": "26.1",
    },
)
PROFILES = {profile.name: profile for profile in (ANDROID, IOS)}


class HostedLogin:
    def __init__(
        self,
        profile: OAuthProfile,
        hardware_id: str,
        *,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self.profile = profile
        self.hardware_id = hardware_id
        self._clock = clock
        self._pending: tuple[str, str, float] | None = None  # state, verifier, deadline

    @property
    def expected_state(self) -> str:
        return self._pending[0] if self._pending else ""

    def start(self) -> str:
        verifier, challenge = generate_pkce_pair()
        state = secrets.token_urlsafe(32)
        self._pending = (state, verifier, self._clock() + LOGIN_WINDOW_S)
        query = {
            "client_id": self.profile.client_id,
            "redirect_uri": self.profile.redirect_uri,
            "response_type": "code",
            "scope": bp_const.OAUTH_SCOPE,
            "state": state,
            "code_challenge": challenge,
            "code_challenge_method": "S256",
            "hardware_id": self.hardware_id,
            **self.profile.authorize_extra,
        }
        return f"{bp_const.OAUTH_AUTHORIZE_URL}?{urlencode(query)}"

    def consume(self, callback_url: str) -> tuple[str, str]:
        """Return (authorization code, PKCE verifier). The pending sign-in is spent
        whether or not the callback is accepted."""
        pending, self._pending = self._pending, None
        if pending is None:
            raise SpikeError("no sign-in is waiting for a callback; start again")
        state, verifier, deadline = pending
        if deadline <= self._clock():
            raise SpikeError("the 15 minute sign-in window has passed; start again")
        code = check_callback(callback_url, self.profile.redirect_uri, state)
        return code, verifier
