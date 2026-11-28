"""The two candidate Blink clients, each behind interface.BlinkAccess."""

from __future__ import annotations

from ..interface import BlinkAccess
from ..reqlog import RequestLog
from ..tokenstore import TokenStore

BACKENDS = ("blinkpy", "madmachinations")
ALIASES = {"mm": "madmachinations", "bp": "blinkpy"}


def canonical(name: str) -> str:
    name = ALIASES.get(name.lower(), name.lower())
    if name not in BACKENDS:
        raise ValueError(f"unknown backend '{name}'")
    return name


def create(name: str, session, store: TokenStore, log: RequestLog, **options) -> BlinkAccess:
    """Build one backend. The other library is not even imported."""
    name = canonical(name)
    if name == "blinkpy":
        from .blinkpy_backend import BlinkpyAccess

        return BlinkpyAccess(session, store, log, **options)
    from .madmachinations_backend import MadmachinationsAccess

    options.pop("oauth_profile", None)
    return MadmachinationsAccess(session, store, log, **options)
