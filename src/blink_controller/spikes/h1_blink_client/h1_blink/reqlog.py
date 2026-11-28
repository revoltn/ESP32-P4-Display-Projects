"""A record of every HTTP request, and a last line of defence in front of the wire.

Both libraries are given an aiohttp session carrying this trace. It does two
things without touching either library:

* It writes down method, redacted path, status and duration of each request, so
  the report can say how many calls each library needs for a step.
* Before a request leaves, it checks the address. Requests to hosts other than
  Blink's REST and OAuth hosts are refused, and so are the calls this spike
  must never make: a scripted sign-in (B5), push registration (H4), reading the
  USB clip list (B15), formatting the drive or deleting clips.

The check sees the first address of a request. aiohttp drops the Authorization
header itself when a redirect leaves the origin.
"""

from __future__ import annotations

import re
import time
from dataclasses import dataclass
from types import SimpleNamespace

import aiohttp
from yarl import URL

from .interface import ForbiddenRequest

REST_SUFFIX = ".immedia-semi.com"
OAUTH_HOST = "api.oauth.blink.com"
_LOOPBACK = frozenset({"127.0.0.1", "localhost", "::1"})

_FORBIDDEN_PATHS: tuple[tuple[re.Pattern[str], str], ...] = (
    (re.compile(r"/oauth/v2/(signin|authorize|2fa/verify|verify_otp)(/|$)"),
     "a scripted sign-in; only a person signs in, in a browser (B5)"),
    (re.compile(r"/clients/[^/]+/update/?$"), "push registration (spike H4)"),
    (re.compile(r"/api/v\d+/notification/?$"), "push acknowledgement (spike H4)"),
    (re.compile(r"/local_storage/manifest(/|$)"), "reading the USB clip list (B15)"),
    (re.compile(r"/local_storage/media(/|$)"), "reading the USB clip list (B15)"),
    (re.compile(r"/local_storage/format/?$"), "formatting the USB drive"),
)
_NUMERIC_SEGMENT = re.compile(r"(?<=/)\d+(?=/|$)")
_LONG_SEGMENT = re.compile(r"(?<=/)[A-Za-z0-9_%.~-]{24,}(?=/|$)")


def host_class(host: str | None) -> str:
    host = (host or "").lower()
    if host in _LOOPBACK:
        return "local"
    if host == OAUTH_HOST:
        return "oauth"
    if host.endswith(REST_SUFFIX):
        return "rest"
    return "other"


def redacted_path(url: URL) -> str:
    path = _NUMERIC_SEGMENT.sub("<id>", url.path)
    return _LONG_SEGMENT.sub("<opaque>", path)


def check_allowed(method: str, url: URL) -> None:
    """Raise ForbiddenRequest for anything this spike must not send."""
    kind = host_class(url.host)
    if kind == "other":
        raise ForbiddenRequest("request to a host that is not Blink's REST or OAuth service")
    if kind != "local" and url.scheme != "https":
        raise ForbiddenRequest("plain-HTTP request to Blink refused")
    if method.upper() == "DELETE":
        raise ForbiddenRequest("this spike sends no DELETE requests")
    for pattern, why in _FORBIDDEN_PATHS:
        if pattern.search(url.path):
            raise ForbiddenRequest(f"refused: {why}")


@dataclass
class Entry:
    method: str
    host: str
    path: str
    status: int | str
    ms: int

    def as_dict(self) -> dict:
        return {
            "method": self.method, "host": self.host, "path": self.path,
            "status": self.status, "ms": self.ms,
        }


class RequestLog:
    def __init__(self) -> None:
        self.entries: list[Entry] = []
        self.refused: list[str] = []

    def mark(self) -> int:
        return len(self.entries)

    def since(self, mark: int) -> list[dict]:
        return [entry.as_dict() for entry in self.entries[mark:]]

    def last_status(self, fragment: str = "") -> int | str | None:
        for entry in reversed(self.entries):
            if fragment in entry.path:
                return entry.status
        return None

    def trace_config(self) -> aiohttp.TraceConfig:
        config = aiohttp.TraceConfig()

        async def on_start(session, context: SimpleNamespace, params) -> None:
            try:
                check_allowed(params.method, params.url)
            except ForbiddenRequest as error:
                self.refused.append(str(error))
                self.entries.append(
                    Entry(params.method, host_class(params.url.host),
                          redacted_path(params.url), "refused", 0)
                )
                raise
            context.started = time.monotonic()

        async def on_end(session, context: SimpleNamespace, params) -> None:
            self.entries.append(
                Entry(
                    params.method,
                    host_class(params.url.host),
                    redacted_path(params.url),
                    params.response.status,
                    int((time.monotonic() - getattr(context, "started", time.monotonic())) * 1000),
                )
            )

        async def on_exception(session, context: SimpleNamespace, params) -> None:
            self.entries.append(
                Entry(
                    params.method,
                    host_class(params.url.host),
                    redacted_path(params.url),
                    f"error:{type(params.exception).__name__}",
                    int((time.monotonic() - getattr(context, "started", time.monotonic())) * 1000),
                )
            )

        config.on_request_start.append(on_start)
        config.on_request_end.append(on_end)
        config.on_request_exception.append(on_exception)
        return config


def new_session(log: RequestLog) -> aiohttp.ClientSession:
    """The one place a ClientSession is made. Cookies are not kept: nothing here
    needs them, and a cookie jar is how a scripted sign-in would hold its state."""
    return aiohttp.ClientSession(
        trace_configs=[log.trace_config()],
        cookie_jar=aiohttp.DummyCookieJar(),
    )
