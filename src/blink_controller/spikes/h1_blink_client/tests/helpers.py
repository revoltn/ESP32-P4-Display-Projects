"""Shared test helpers: saved sessions and backend construction against FakeBlink."""

from __future__ import annotations

import asyncio
import socket
import ssl
import time
from urllib.parse import parse_qs, urlencode, urlsplit

import fake_blink

from h1_blink import backends

BACKENDS = ("blinkpy", "madmachinations")
HARDWARE_ID = "0F0E0D0C-0B0A-4908-8706-050403020100"


def saved_session(name: str, *, expires_in: float = 3600.0) -> dict:
    """A token file as each backend writes it after a successful sign-in."""
    if name == "blinkpy":
        return {
            "oauth_profile": "android",
            "hardware_id": HARDWARE_ID,
            "token": "access-0",
            "refresh_token": "refresh-0",
            "expires_in": 3600,
            "expiration_date": time.time() + expires_in,
            "host": "prsg.immedia-semi.com",
            "region_id": "prsg",
            "account_id": fake_blink.ACCOUNT,
            "client_id": fake_blink.CLIENT,
            "user_id": None,
        }
    return {
        "hardware_id": HARDWARE_ID.lower(),
        "access_token": "access-0",
        "refresh_token": "refresh-0",
        "expires_at": time.time() + expires_in,
        "tier": "prsg",
        "account_id": fake_blink.ACCOUNT,
        "client_id": fake_blink.CLIENT,
        "email": fake_blink.EMAIL,
    }


def make_backend(name, http, store, fake, monkeypatch, *, session=True, expires_in=3600.0, **options):
    """Build a backend whose REST root and token endpoint are the fake server."""
    client_session, log = http
    token_store = store(name)
    if session:
        token_store.save(saved_session(name, expires_in=expires_in))
        token_store.saves = 0
    if name == "blinkpy":
        options.setdefault("_test_token_url", fake.token_url)
    else:
        monkeypatch.setattr(
            "h1_blink._vendor.blink_live_client.auth.OAUTH_ROOT", fake.root
        )
    access = backends.create(name, client_session, token_store, log, _test_root=fake.root, **options)

    async def instant(seconds: float) -> None:
        access.slept.append(seconds)

    access.slept = []
    access._sleep = instant
    access.gate._sleep = instant
    return access


def callback_for(login_url: str, redirect: str, *, code: str = "auth-code-1", state: str | None = None) -> str:
    query = parse_qs(urlsplit(login_url).query)
    return redirect + "?" + urlencode({"code": code, "state": state or query["state"][0]})


def route_relay(monkeypatch, relay, authority, *, trusted: bool = True) -> None:
    """Let madmachinations' relay client reach the fake relay.

    That client only accepts a public address or a *.immedia-semi.com name, always
    on port 443, and verifies the certificate against its pinned file. So the
    name is resolved to a public-looking address, the connection is carried to
    the fake relay's port on 127.0.0.1, and (when `trusted`) the test authority
    takes the place of the pinned file. Its own tests do the same.
    """
    loop = asyncio.get_running_loop()
    real_resolve = loop.getaddrinfo
    real_open = asyncio.open_connection

    async def resolve(host, *args, **kwargs):
        if host == relay.hostname:
            return [(socket.AF_INET, socket.SOCK_STREAM, 6, "", ("1.1.1.1", 443))]
        return await real_resolve(host, *args, **kwargs)

    async def open_connection(host=None, port=None, **kwargs):
        if host == "1.1.1.1" and port == 443:
            assert kwargs["ssl"].verify_mode == ssl.CERT_REQUIRED
            assert kwargs["ssl"].check_hostname
            return await real_open("127.0.0.1", relay.port, **kwargs)
        return await real_open(host, port, **kwargs)

    monkeypatch.setattr(loop, "getaddrinfo", resolve)
    monkeypatch.setattr(asyncio, "open_connection", open_connection)
    if trusted:

        def context() -> ssl.SSLContext:
            made = ssl.create_default_context()
            made.minimum_version = ssl.TLSVersion.TLSv1_2
            authority.configure_trust(made)
            return made

        monkeypatch.setattr("h1_blink._vendor.blink_live_client.immis.tls_context", context)
