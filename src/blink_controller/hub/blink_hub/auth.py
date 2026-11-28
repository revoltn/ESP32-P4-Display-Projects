"""Who is calling (technical approach 5.11, kents_plan_v02 2.2).

Web listener, in this order:

1. The peer address must be in ``trusted_proxies``. This is checked BEFORE any identity header is
   read (rule C34): a header from anyone else is worthless, so it is not even looked at. Not
   trusted -> 401. ``X-Forwarded-For``, ``Forwarded`` and ``X-Real-IP`` never take part: uvicorn
   runs with ``proxy_headers`` off, so the peer is the TCP peer and nothing a client sends changes it.
2. ``Remote-User`` / ``Remote-Email`` / ``Remote-Name`` / ``Remote-Role`` as set by the proxy.
   Neither a user nor an e-mail -> 401. Names are matched exactly in this hyphenated form (case
   does not matter, as in HTTP): ``Remote_User`` and other spellings are not identity headers and
   are ignored. An identity header that arrives more than once is refused (401): a proxy that
   appends its value instead of replacing the client's would otherwise let the client's copy win.
3. Role by fixed precedence, highest first: ``admin``, ``family``, ``viewer`` (rule C35). Sources: the
   proxy's role header mapped through ``webapp.roles``, ``webapp.users`` and ``system.people``; the
   highest found wins. No recognised role -> the configured default, which is "none": 403.
4. Break-glass: active only when ALL of these hold, and otherwise never looked at:
   - ``BLINK_HUB_BREAK_GLASS_TOKEN`` is set in the hub's environment (at least 16 characters; empty
     by default, so the path is off unless someone turns it on);
   - the request comes straight to the web listener, from a peer that is NOT a trusted proxy (a
     token that arrives through the proxy is ignored and the request is judged by its identity
     headers like any other, so a signed-in person cannot step up with it);
   - the request carries ``Authorization: Bearer <token>`` matching in constant time, and no
     ``Remote-*`` header at all (refused with 401 ``break_glass_refused`` otherwise).
   The caller is then the local admin ``break-glass``. Every such request is written to the audit
   log (access.py), and the hub logs a warning at start while the variable is set. It exists for
   first setup, before the proxy's address is known; unset it afterwards.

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

from .config_models import PersonCfg, WebappCfg

log = logging.getLogger(__name__)

_ROLE_SPLIT = re.compile(r"[,;|\s]+")
IDENTITY_PREFIX = "remote-"
IDENTITY_HEADERS = ("remote-user", "remote-email", "remote-name", "remote-role")
BREAK_GLASS_USER = "break-glass"

# The ordered role model (kents_plan_v02 2.2), lowest first. A role may do what every role before it may.
ROLES: tuple[str, ...] = ("viewer", "family", "admin")


def role_rank(role: str | None) -> int:
    """Position in ROLES; -1 for anything else (an unknown role allows nothing)."""
    try:
        return ROLES.index(role or "")
    except ValueError:
        return -1


def role_at_least(role: str | None, minimum: str) -> bool:
    if minimum not in ROLES:
        raise ValueError(f"unknown role {minimum!r}")
    return role_rank(role) >= role_rank(minimum)


class AuthError(Exception):
    def __init__(self, status: int, code: str, detail: str = "") -> None:
        super().__init__(detail or code)
        self.status = status
        self.code = code
        self.detail = detail or code


@dataclass(frozen=True)
class WebUser:
    user: str  # the sign-in name as the proxy sent it (Remote-User, else Remote-Email): the identity everything is keyed by
    role: str  # "admin", "family" or "viewer"
    email: str | None = None
    name: str | None = None  # the person's display name from system.people, else the proxy's Remote-Name
    break_glass: bool = False
    person: str | None = None  # system.people id, when the sign-in name is listed there

    @property
    def is_admin(self) -> bool:
        return self.role == "admin"

    def at_least(self, minimum: str) -> bool:
        return role_at_least(self.role, minimum)

    @property
    def label(self) -> str:
        """What a person reads: the display name when known, else the sign-in name."""
        return self.name or self.user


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


def find_person(people: Iterable[PersonCfg], user: str | None, email: str | None) -> PersonCfg | None:
    """The system.people entry one of whose sign-in names is the user or the e-mail (case-insensitive)."""
    wanted = {i.casefold() for i in (user, email) if i}
    if not wanted:
        return None
    for person in people:
        if any(login.casefold() in wanted for login in person.logins):
            return person
    return None


def resolve_role(cfg: WebappCfg, user: str | None, email: str | None, role_header: str | None,
                 people: Iterable[PersonCfg] = ()) -> str | None:
    """admin, family, viewer or None. Fixed order, highest first; unknown falls to the default."""
    offered = {r.casefold() for r in _ROLE_SPLIT.split(role_header or "") if r}
    by_user = {k.casefold(): v for k, v in cfg.users.items()}
    personal = {by_user.get(i.casefold()) for i in (user, email) if i}
    person = find_person(people, user, email)
    if person is not None:
        personal.add(person.role)
    for role in reversed(ROLES):
        if offered & cfg.roles.names(role) or role in personal:  # type: ignore[arg-type]
            return role
    return "viewer" if cfg.default_role == "viewer" else None


def identify(
    *,
    peer: str | None,
    headers: Mapping[str, str],
    webapp: WebappCfg,
    extra_trusted: Iterable[str] = (),
    break_glass_token: str = "",
    people: Iterable[PersonCfg] = (),
) -> WebUser:
    """Authenticate a request on the web listener. Raises AuthError (401 or 403)."""
    networks = parse_networks([*webapp.trusted_proxies, *extra_trusted])
    trusted = peer_trusted(peer, networks)

    if break_glass_token and not trusted:
        scheme, _, value = (headers.get("authorization") or "").partition(" ")
        if scheme.lower() == "bearer" and value and _token_matches(value.strip(), break_glass_token):
            if has_identity_headers(headers.keys()):
                raise AuthError(401, "break_glass_refused", "a break-glass request must not carry identity headers")
            return WebUser(user=BREAK_GLASS_USER, role="admin", name="Local admin (break-glass)", break_glass=True)

    if not trusted:
        raise AuthError(401, "untrusted_peer", "requests must come through the reverse proxy")

    # Only now are the identity headers read, by their exact names.
    user, email, name, role_header = (_identity_value(headers, h) for h in IDENTITY_HEADERS)
    if not user and not email:
        raise AuthError(401, "no_identity", "the proxy sent no Remote-User or Remote-Email")
    people = list(people)
    role = resolve_role(webapp, user or None, email or None, role_header or None, people)
    if role is None:
        raise AuthError(403, "no_role", "this account has no role here")
    person = find_person(people, user or None, email or None)
    return WebUser(
        user=user or email, role=role, email=email or None,
        name=(person.name if person is not None else None) or name or None,
        person=person.id if person is not None else None,
    )
