"""Who is calling (technical approach 5.11).

Web listener, in this order:

1. The peer address must be in ``trusted_proxies``. This is checked BEFORE any identity header is
   read (rule C34): a header from anyone else is worthless, so it is not even looked at. Not
   trusted -> 401.
2. ``Remote-User`` / ``Remote-Email`` / ``Remote-Name`` / ``Remote-Role`` as set by the proxy.
   Neither a user nor an e-mail -> 401. Names are matched exactly in this hyphenated form (case
   does not matter, as in HTTP): ``Remote_User`` and other spellings are not identity headers and
   are ignored. An identity header that arrives more than once is refused (401): a proxy that
   appends its value instead of replacing the client's would otherwise let the client's copy win.
3. Role by fixed precedence, ``admin`` first (rule C35). No recognised role -> the configured
   default, which is "none": 403.
4. Break-glass: when ``BLINK_HUB_BREAK_GLASS_TOKEN`` is set in the environment, a request carrying
   ``Authorization: Bearer <token>`` is the local admin. It exists for first setup, before the
   proxy's address is known, and is off unless the variable is set.

Device listener: ``X-Device-Id`` + ``X-Api-Key`` compared in constant time; any request carrying a
``Remote-*`` header is refused, so a display key can never be combined with a forged identity.
"""

from __future__ import annotations

import hashlib
import hmac
import ipaddress
import logging
import re
from dataclasses import dataclass
from typing import Iterable, Mapping

from .config_models import WebappCfg

log = logging.getLogger(__name__)

_ROLE_SPLIT = re.compile(r"[,;|\s]+")
IDENTITY_PREFIX = "remote-"
IDENTITY_HEADERS = ("remote-user", "remote-email", "remote-name", "remote-role")


class AuthError(Exception):
    def __init__(self, status: int, code: str, detail: str = "") -> None:
        super().__init__(detail or code)
        self.status = status
        self.code = code
        self.detail = detail or code


@dataclass(frozen=True)
class WebUser:
    user: str
    role: str  # "admin" or "viewer"
    email: str | None = None
    name: str | None = None
    break_glass: bool = False

    @property
    def is_admin(self) -> bool:
        return self.role == "admin"


def parse_networks(items: Iterable[str]) -> list[ipaddress.IPv4Network | ipaddress.IPv6Network]:
    out = []
    for item in items:
        try:
            out.append(ipaddress.ip_network(item.strip(), strict=False))
        except ValueError:
            log.warning("auth: ignoring trusted proxy entry %r", item)
    return out


def peer_trusted(peer: str | None, networks: Iterable[ipaddress.IPv4Network | ipaddress.IPv6Network]) -> bool:
    if not peer:
        return False
    try:
        address = ipaddress.ip_address(peer.split("%", 1)[0])
    except ValueError:
        return False
    mapped = getattr(address, "ipv4_mapped", None)
    if mapped is not None:
        address = mapped
    return any(address.version == net.version and address in net for net in networks)


def has_identity_headers(header_names: Iterable[str]) -> bool:
    """Any ``Remote-*`` header, hyphenated exactly (``Remote_User`` is not one)."""
    return any(name.lower().startswith(IDENTITY_PREFIX) for name in header_names)


def _identity_value(headers: Mapping[str, str], name: str) -> str:
    """One identity header's value, stripped; "" when absent. Refuses a repeated header."""
    getlist = getattr(headers, "getlist", None)
    if getlist is not None:
        values = getlist(name)
        if len(values) > 1:
            raise AuthError(401, "ambiguous_identity", f"the {name} header arrived more than once")
        return values[0].strip() if values else ""
    return (headers.get(name) or "").strip()


def _token_matches(given: str, expected: str) -> bool:
    return hmac.compare_digest(hashlib.sha256(given.encode("utf-8", "replace")).digest(),
                               hashlib.sha256(expected.encode("utf-8")).digest())


def resolve_role(cfg: WebappCfg, user: str | None, email: str | None, role_header: str | None) -> str | None:
    """admin, viewer or None. Fixed order: admin wins over viewer; unknown falls to the default."""
    offered = {r.casefold() for r in _ROLE_SPLIT.split(role_header or "") if r}
    by_user = {k.casefold(): v for k, v in cfg.users.items()}
    personal = {by_user.get(i.casefold()) for i in (user, email) if i}
    for role in ("admin", "viewer"):
        if offered & cfg.roles.names(role) or role in personal:
            return role
    return "viewer" if cfg.default_role == "viewer" else None


def identify(
    *,
    peer: str | None,
    headers: Mapping[str, str],
    webapp: WebappCfg,
    extra_trusted: Iterable[str] = (),
    break_glass_token: str = "",
) -> WebUser:
    """Authenticate a request on the web listener. Raises AuthError (401 or 403)."""
    if break_glass_token:
        scheme, _, value = (headers.get("authorization") or "").partition(" ")
        if scheme.lower() == "bearer" and value and _token_matches(value.strip(), break_glass_token):
            return WebUser(user="break-glass", role="admin", name="Local admin (break-glass)", break_glass=True)

    networks = parse_networks([*webapp.trusted_proxies, *extra_trusted])
    if not peer_trusted(peer, networks):
        raise AuthError(401, "untrusted_peer", "requests must come through the reverse proxy")

    # Only now are the identity headers read, by their exact names.
    user, email, name, role_header = (_identity_value(headers, h) for h in IDENTITY_HEADERS)
    if not user and not email:
        raise AuthError(401, "no_identity", "the proxy sent no Remote-User or Remote-Email")
    role = resolve_role(webapp, user or None, email or None, role_header or None)
    if role is None:
        raise AuthError(403, "no_role", "this account has no role here")
    return WebUser(user=user or email, role=role, email=email or None, name=name or None)
