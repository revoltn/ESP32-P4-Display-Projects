"""The last line of defence in front of the wire for every request to Blink.

Adapted from spike H1 (``spikes/h1_blink_client/h1_blink/reqlog.py``). The aiohttp session the
Blink client is given carries this trace. Before a request leaves, it checks the address:

- only Blink's REST hosts (``*.immedia-semi.com``) and its OAuth host, and only over https;
- never a scripted sign-in (B5: only a person signs in, in a browser);
- push registration (``POST /clients/{id}/update``) and acknowledgement (``POST /api/v*/notification``)
  only while BOTH push switches are on (``system.push_events`` and ``BLINK_HUB_PUSH``; the hub passes a
  callable that is asked at every request), never otherwise (spike H4, which needs the owner's consent);
- never the USB clip list (B15: it makes the Blink app show "system busy"), never a format, never a
  DELETE.

It also counts requests per minute, so the system page can show how busy the hub is with Blink. It
records method, host class and status only; never a path with ids, a query or a header.
"""

from __future__ import annotations

import re
import time
from collections import deque
from collections.abc import Callable
from types import SimpleNamespace

import aiohttp
from yarl import URL

REST_SUFFIX = ".immedia-semi.com"
OAUTH_HOST = "api.oauth.blink.com"
_LOOPBACK = frozenset({"127.0.0.1", "localhost", "::1"})

# The two paths of spike H4: closed unless the push gate says both switches are on. Nothing else opens.
PUSH_PATHS: tuple[tuple[re.Pattern[str], str], ...] = (
    (re.compile(r"/clients/[^/]+/update/?$"), "push registration (spike H4)"),
    (re.compile(r"/api/v\d+/notification/?$"), "push acknowledgement (spike H4)"),
)

_FORBIDDEN_PATHS: tuple[tuple[re.Pattern[str], str], ...] = (
    (re.compile(r"/oauth/v2/(signin|authorize|2fa/verify|verify_otp)(/|$)"), "a scripted sign-in (B5)"),
    (re.compile(r"/local_storage/manifest(/|$)"), "reading the USB clip list (B15)"),
    (re.compile(r"/local_storage/media(/|$)"), "reading the USB clip list (B15)"),
    (re.compile(r"/local_storage/format/?$"), "formatting the USB drive"),
    (re.compile(r"/cameras/[^/]+/delete/?$|/networks/[^/]+/delete/?$"), "deleting a device or system"),
)


class ForbiddenRequest(Exception):
    """A request the hub must never send was stopped before it left."""


def host_class(host: str | None) -> str:
    host = (host or "").lower()
    if host in _LOOPBACK:
        return "local"
    if host == OAUTH_HOST:
        return "oauth"
    if host.endswith(REST_SUFFIX):
        return "rest"
    return "other"


def check_allowed(method: str, url: URL, *, allow_local: bool = False, allow_push: bool = False) -> None:
    kind = host_class(url.host)
    if kind == "other" or (kind == "local" and not allow_local):
        raise ForbiddenRequest("request to a host that is not Blink's REST or OAuth service")
    if kind != "local" and url.scheme != "https":
        raise ForbiddenRequest("plain-HTTP request to Blink refused")
    if method.upper() == "DELETE":
        raise ForbiddenRequest("the hub sends no DELETE requests to Blink")
    for pattern, why in PUSH_PATHS:
        if pattern.search(url.path):
            if allow_push and method.upper() == "POST":
                return
            raise ForbiddenRequest(f"refused: {why}" + ("" if allow_push else ": both push switches must be on"))
    for pattern, why in _FORBIDDEN_PATHS:
        if pattern.search(url.path):
            raise ForbiddenRequest(f"refused: {why}")


class RequestCounter:
    """Requests in the last hour, and refusals, for the system page."""

    def __init__(self) -> None:
        self.times: deque[float] = deque()
        self.refused = 0
        self.last_status: int | None = None

    def note(self, status: int | None) -> None:
        now = time.monotonic()
        self.times.append(now)
        while self.times and now - self.times[0] > 3600:
            self.times.popleft()
        self.last_status = status

    def per_hour(self) -> int:
        now = time.monotonic()
        while self.times and now - self.times[0] > 3600:
            self.times.popleft()
        return len(self.times)


def trace_config(
    counter: RequestCounter, *, allow_local: bool = False, push_gate: Callable[[], bool] | None = None,
) -> aiohttp.TraceConfig:
    config = aiohttp.TraceConfig()

    async def on_start(session, context: SimpleNamespace, params) -> None:
        try:
            check_allowed(params.method, params.url, allow_local=allow_local, allow_push=bool(push_gate and push_gate()))
        except ForbiddenRequest:
            counter.refused += 1
            raise

    async def on_end(session, context: SimpleNamespace, params) -> None:
        counter.note(params.response.status)

    async def on_exception(session, context: SimpleNamespace, params) -> None:
        counter.note(None)

    config.on_request_start.append(on_start)
    config.on_request_end.append(on_end)
    config.on_request_exception.append(on_exception)
    return config


def new_session(
    counter: RequestCounter, *, allow_local: bool = False, push_gate: Callable[[], bool] | None = None,
) -> aiohttp.ClientSession:
    """No cookie jar: nothing here needs one, and a cookie jar is how a scripted sign-in keeps state."""
    return aiohttp.ClientSession(
        trace_configs=[trace_config(counter, allow_local=allow_local, push_gate=push_gate)],
        cookie_jar=aiohttp.DummyCookieJar(),
    )
