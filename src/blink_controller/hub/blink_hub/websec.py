"""Browser-facing defences of the web listener: the Origin rule and the security headers (kents_plan_v02 2.1).

Origin rule (CSRF): a state-changing request (POST, PUT, PATCH, DELETE) and every WebSocket upgrade
must come from the app's own pages. The origin is the ``Origin`` header, or, without one, the origin of
``Referer``. It is accepted when it is

- the origin of ``webapp.public_url``, or
- the address the browser itself used: the same host and port as the request's ``Host`` header
  (behind a proxy that keeps ``Host``, as the usual ones do; a page on another site cannot change the
  ``Host`` its browser sends), or
- listed in ``webapp.allowed_origins`` (for development).

``null``, a different port or another host is refused with 403 ``bad_origin`` (a WebSocket is closed
with 1008 before it opens). A request with neither ``Origin`` nor ``Referer`` comes from a program,
not from a page (every current browser sends ``Origin`` on these requests), and is allowed unless it
carries a ``Sec-Fetch-*`` header, which only browsers send. Programs still need a signed-in identity
or the break-glass token, so this opens nothing for a page on another site.

Headers: every response of the web listener (pages, API, media, errors) gets ``SECURITY_HEADERS``
plus a ``Content-Security-Policy`` whose ``connect-src`` names the WebSocket address of the host the
browser used, and cache rules that keep API answers and media out of shared caches.
"""

from __future__ import annotations

import logging
import re
from typing import Any, Iterable, Mapping
from urllib.parse import urlsplit

from starlette.datastructures import Headers, MutableHeaders
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from . import API_PREFIX

log = logging.getLogger(__name__)

STATE_CHANGING = frozenset({"POST", "PUT", "PATCH", "DELETE"})
_HOST_OK = re.compile(r"^[A-Za-z0-9.\-]+(:\d{1,5})?$|^\[[0-9A-Fa-f:.]+\](:\d{1,5})?$")
_DEFAULT_PORT = {"http": 80, "https": 443, "ws": 80, "wss": 443}

# The policy, without connect-src (added per request). Notes on each source:
#   script-src blob:  the talk microphone's AudioWorklet module is made from a Blob (api/talk.ts)
#   img-src data: blob:  inline SVG/data pictures in the CSS; still previews made in the page
#   media-src blob:  live view plays through Media Source Extensions (mpegts.js), a blob: address
#   worker-src/manifest-src 'self'  the installable app's service worker and manifest at the site root
CSP_BASE = (
    "default-src 'self'",
    "script-src 'self' blob:",
    "style-src 'self'",
    "img-src 'self' data: blob:",
    "media-src 'self' blob:",
    "font-src 'self'",
    "worker-src 'self'",
    "manifest-src 'self'",
    "frame-src 'none'",
    "frame-ancestors 'none'",
    "base-uri 'self'",
    "form-action 'self'",
    "object-src 'none'",
)

PERMISSIONS_POLICY = ", ".join((
    "microphone=(self)",  # talk to a camera (getUserMedia)
    "camera=()", "geolocation=()", "payment=()", "usb=()", "serial=()", "hid=()", "bluetooth=()", "midi=()",
    "magnetometer=()", "gyroscope=()", "accelerometer=()", "display-capture=()", "xr-spatial-tracking=()",
))

SECURITY_HEADERS = {
    "x-content-type-options": "nosniff",
    "x-frame-options": "DENY",
    "referrer-policy": "same-origin",
    "permissions-policy": PERMISSIONS_POLICY,
    "cross-origin-opener-policy": "same-origin",
    "cross-origin-resource-policy": "same-origin",
}


def origin_of(url: str | None) -> str | None:
    """``scheme://host[:port]`` in lower case with a default port dropped; None when it is not one."""
    if not url:
        return None
    try:
        parts = urlsplit(url.strip())
        port = parts.port
    except ValueError:
        return None
    if parts.scheme not in ("http", "https") or not parts.hostname:
        return None
    host = parts.hostname.lower()
    if ":" in host:
        host = f"[{host}]"
    return f"{parts.scheme}://{host}" + (f":{port}" if port and port != _DEFAULT_PORT[parts.scheme] else "")


def _netloc(origin: str) -> str:
    """host[:port] of an origin, with the scheme's default port made explicit."""
    scheme, _, rest = origin.partition("://")
    if re.search(r":\d+$", rest):
        return rest
    return f"{rest}:{_DEFAULT_PORT.get(scheme, 80)}"


def _host_netloc(host: str | None, scheme_hint: str) -> str | None:
    if not host or not _HOST_OK.match(host):
        return None
    host = host.lower()
    if re.search(r":\d+$", host):
        return host
    return f"{host}:{_DEFAULT_PORT.get(scheme_hint, 80)}"


def check_origin(method: str, headers: Mapping[str, str], *, public_url: str, allowed: Iterable[str],
                 websocket: bool = False) -> tuple[bool, str | None]:
    """(allowed, the origin judged). Safe methods are not checked."""
    if not websocket and method.upper() not in STATE_CHANGING:
        return True, None
    raw = headers.get("origin")
    origin = None
    if raw is not None:
        origin = origin_of(raw) if raw.strip().lower() != "null" else None
        if origin is None:
            return False, raw.strip()[:200] or "null"
    else:
        referer = headers.get("referer")
        if referer:
            origin = origin_of(referer)
            if origin is None:
                return False, "referer:" + referer[:200]
    if origin is None:
        browser = any(name.lower().startswith("sec-fetch-") for name in headers.keys())
        return (not browser), None if not browser else "(none, from a browser)"
    own = {o for o in (origin_of(public_url), *allowed) if o}
    if origin in own:
        return True, origin
    scheme = origin.partition("://")[0]
    if _host_netloc(headers.get("host"), scheme) == _netloc(origin):
        return True, origin
    return False, origin


def csp(host: str | None, public_url: str) -> str:
    """The policy for one response: connect-src names the WebSocket addresses of the page's own host."""
    sources = ["'self'"]
    hosts = []
    if host and _HOST_OK.match(host):
        hosts.append(host.lower())
    pub = urlsplit(public_url) if public_url else None
    if pub is not None and pub.netloc and _HOST_OK.match(pub.netloc):
        hosts.append(pub.netloc.lower())
    for h in dict.fromkeys(hosts):
        sources += [f"ws://{h}", f"wss://{h}"]
    return "; ".join((*CSP_BASE, "connect-src " + " ".join(sources)))


def cache_rule(path: str, existing: str | None) -> str | None:
    """Cache-Control for a response that set none (None = leave it), and ``public`` never survives."""
    if existing:
        if "public" in existing.lower():
            return re.sub(r"(?i)\bpublic\b", "private", existing)
        return None
    if path.startswith(f"{API_PREFIX}/"):
        return "no-store"
    if path.startswith("/assets/"):
        return "private, max-age=31536000, immutable"  # hashed file names
    return "no-cache"


class SecurityHeaders:
    """ASGI middleware, the outermost on the web listener: headers on every HTTP response it sends."""

    def __init__(self, app: ASGIApp, public_url: Any) -> None:
        self.app = app
        self.public_url = public_url  # a callable: the configuration can change while running

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return
        host = Headers(scope=scope).get("host")
        path = scope.get("path", "")

        async def send_with_headers(message: Message) -> None:
            if message["type"] == "http.response.start":
                headers = MutableHeaders(scope=message)
                for name, value in SECURITY_HEADERS.items():
                    headers[name] = value
                headers["content-security-policy"] = csp(host, self.public_url())
                rule = cache_rule(path, headers.get("cache-control"))
                if rule is not None:
                    headers["cache-control"] = rule
            await send(message)

        await self.app(scope, receive, send_with_headers)
