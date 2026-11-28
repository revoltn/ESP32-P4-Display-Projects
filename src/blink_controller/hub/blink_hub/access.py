"""Who may call what on the web listener, and the audit trail of what they did (kents_plan_v02 2.2, 2.1).

The role model is ordered: ``viewer < family < admin`` (auth.ROLES). Every route and WebSocket on the
web listener declares its LOWEST allowed role with exactly one ``Require`` dependency, usually through
one of the three aliases::

    @app.get(f"{P}/thing")
    async def thing(user: Viewer) -> ...           # any signed-in role (``User`` is the same)

    @app.post(f"{P}/thing/{{thing_id}}/poke")
    async def poke(thing_id: str, user: Family):   # family and admin

    @app.delete(f"{P}/thing/{{thing_id}}")
    async def remove(thing_id: str, user: Admin):  # admin only

A route that needs its own action name or an audit row on a GET uses
``Annotated[WebUser, Depends(Require("family", action="export_zip", audit=True))]``.

``create_web_app`` calls ``check_routes`` at the end: a route without exactly one ``Require`` stops
the hub from starting, and tests/test_access.py enumerates the routes as well. A field that needs a
higher role than its route (``pinned`` on PATCH /events/{id}) is checked with ``demand``.

Audit: the web listener's gate (``ProxyAuth`` in api_web.py) gives each request a ``Trail``; the
``Require`` dependency fills in the action (its ``action`` or the route's function name), the role
asked for and the target (the path parameters). The gate writes one ``audit`` row for every
state-changing request (POST, PUT, PATCH, DELETE), every route declared ``audit=True`` and every
break-glass request, with the answer's status, even when the role check refused it. A route adds
fields with ``note(...)``; request bodies are never stored, so secret values never reach the log.
"""

from __future__ import annotations

import logging
from contextvars import ContextVar
from dataclasses import dataclass, field
from typing import Annotated, Any, Iterable

from fastapi import Depends
from fastapi.routing import APIRoute, APIWebSocketRoute
from starlette.exceptions import WebSocketException
from starlette.requests import HTTPConnection

from .api_common import ApiError
from .auth import ROLES, WebUser, role_at_least

log = logging.getLogger(__name__)

STATE_CHANGING = frozenset({"POST", "PUT", "PATCH", "DELETE"})


@dataclass
class Trail:
    """One request's audit record, filled in as it goes; written by the gate when it is worth a row."""

    user: WebUser
    ip: str | None
    peer: str | None
    method: str  # the HTTP method, or "WS" for a WebSocket
    path: str
    action: str | None = None
    minimum: str | None = None
    audit: bool = False
    target: str | None = None
    detail: dict[str, Any] = field(default_factory=dict)
    status: int | None = None
    written: bool = False

    @property
    def wanted(self) -> bool:
        """A row is written for an audited route, and for anything a break-glass caller does."""
        return self.audit or self.user.break_glass

    def claim(self, need: "Require", route: Any, path_params: dict[str, Any]) -> None:
        self.action = need.action or getattr(route, "name", None) or self.action
        self.minimum = need.minimum
        if need.audit is not None:
            self.audit = need.audit
        else:
            self.audit = self.method in STATE_CHANGING
        if self.target is None and path_params:
            self.target = "/".join(str(v) for v in path_params.values())[:300]

    def fallback(self, route: Any) -> None:
        """A state-changing request that matched a route but never reached its Require (a body that is not JSON)."""
        if self.action is None and route is not None and self.method in STATE_CHANGING:
            self.action = getattr(route, "name", None)
            self.audit = True

    def record(self, audit_log: Any) -> None:
        if self.written:
            return
        if not self.wanted:
            return
        self.written = True
        detail = dict(self.detail)
        detail.setdefault("method", self.method)
        detail.setdefault("path", self.path)
        if self.status is not None:
            detail["status"] = self.status
        if self.minimum:
            detail.setdefault("needs", self.minimum)
        if self.user.break_glass:
            detail["via"] = "break_glass"
        if self.peer and self.peer != self.ip:
            detail["peer"] = self.peer
        audit_log.write(
            user=self.user.user, role=self.user.role, ip=self.ip,
            action=self.action or ("break_glass_request" if self.user.break_glass else "request"),
            target=self.target, detail=detail,
        )


_TRAIL: ContextVar[Trail | None] = ContextVar("blink_hub_audit_trail", default=None)


def bind_trail(trail: Trail):
    """Make ``trail`` the current request's (the gate does this); returns the token for ``unbind_trail``."""
    return _TRAIL.set(trail)


def unbind_trail(token) -> None:
    _TRAIL.reset(token)


def current_trail() -> Trail | None:
    return _TRAIL.get()


def note(target: str | None = None, **detail: Any) -> None:
    """Add to the current request's audit row: what it was done to, and any fields (never a secret value)."""
    trail = _TRAIL.get()
    if trail is None:
        return
    if target is not None:
        trail.target = str(target)[:300]
    trail.detail.update(detail)


class Require:
    """The one dependency that guards a web route: the caller's role must be at least ``minimum``.

    ``action``: the audit log's name for the route (default: the route's function name).
    ``audit``: write a row for this route (default: only for POST, PUT, PATCH and DELETE).
    ``code``: the error word of the 403 (default ``<minimum>_required``).
    """

    def __init__(self, minimum: str, *, action: str | None = None, audit: bool | None = None, code: str | None = None) -> None:
        if minimum not in ROLES:
            raise ValueError(f"unknown role {minimum!r}; use one of {', '.join(ROLES)}")
        self.minimum = minimum
        self.action = action
        self.audit = audit
        self.code = code or f"{minimum}_required"

    def __repr__(self) -> str:
        return f"Require({self.minimum!r}, action={self.action!r}, audit={self.audit!r})"

    async def __call__(self, conn: HTTPConnection) -> WebUser:
        state = conn.scope.get("state") or {}
        user: WebUser | None = state.get("user")
        if user is None:  # only reachable if the gate were removed: refuse rather than guess
            raise ApiError(401, "no_identity", "no signed-in user")
        trail: Trail | None = state.get("audit")
        if trail is not None:
            trail.claim(self, conn.scope.get("route"), dict(conn.scope.get("path_params") or {}))
        if not role_at_least(user.role, self.minimum):
            if trail is not None:
                trail.detail["refused"] = self.code
            if conn.scope["type"] == "websocket":
                raise WebSocketException(code=1008, reason=self.code)
            raise ApiError(403, self.code, f"this needs the {self.minimum} role")
        return user


def demand(user: WebUser, minimum: str, what: str) -> None:
    """A part of a request that needs more than its route (e.g. pinning on PATCH /events/{id})."""
    if not role_at_least(user.role, minimum):
        trail = _TRAIL.get()
        if trail is not None:
            trail.detail["refused"] = f"{minimum}_required"
        raise ApiError(403, f"{minimum}_required", f"{what} needs the {minimum} role")


Viewer = Annotated[WebUser, Depends(Require("viewer"))]
Family = Annotated[WebUser, Depends(Require("family"))]
Admin = Annotated[WebUser, Depends(Require("admin"))]


# ---- enumeration --------------------------------------------------------------------------------------


def requirements(route: Any) -> list[Require]:
    """Every Require a route's dependency tree holds."""
    found: list[Require] = []

    def walk(dependant: Any) -> None:
        if isinstance(getattr(dependant, "call", None), Require):
            found.append(dependant.call)
        for sub in getattr(dependant, "dependencies", ()):
            walk(sub)

    walk(getattr(route, "dependant", None))
    return found


def guarded_routes(app: Any) -> Iterable[Any]:
    return [r for r in app.routes if isinstance(r, (APIRoute, APIWebSocketRoute))]


def check_routes(app: Any, open_paths: Iterable[str]) -> dict[str, str]:
    """Every route except the open ones declares exactly one minimum role. Returns {path + methods: role}."""
    open_set = set(open_paths)
    table: dict[str, str] = {}
    missing = []
    for route in guarded_routes(app):
        if route.path in open_set:
            continue
        found = requirements(route)
        methods = ",".join(sorted(getattr(route, "methods", None) or {"WS"}))
        if len(found) != 1:
            missing.append(f"{methods} {route.path} ({len(found)} Require)")
            continue
        table[f"{methods} {route.path}"] = found[0].minimum
    if missing:
        raise RuntimeError("web routes without exactly one declared minimum role (access.Require): " + "; ".join(missing))
    return table
