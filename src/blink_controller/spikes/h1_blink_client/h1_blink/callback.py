"""Check a pasted sign-in callback address. Local, no network.

Rules as in madmachinations' Auth.complete_login (MIT): exact origin and path,
exactly one `code` and one `state`, the state must be ours, no `error`, no
fragment, no whitespace, at most 4096 characters.
"""

from __future__ import annotations

import secrets
from urllib.parse import parse_qs, urlsplit

from .interface import SpikeError


def check_callback(callback_url: str, redirect_uri: str, state: str) -> str:
    """Validate a pasted callback address and return its authorization code."""
    if len(callback_url) > 4096 or any(ord(char) <= 32 for char in callback_url):
        raise SpikeError("the callback address is too long or contains spaces")
    try:
        parts = urlsplit(callback_url)
        query = parse_qs(parts.query, keep_blank_values=True, strict_parsing=True)
    except ValueError:
        raise SpikeError("the callback address could not be read") from None
    if f"{parts.scheme}://{parts.netloc}{parts.path}" != redirect_uri or parts.fragment:
        raise SpikeError("that is not Blink's sign-in callback address")
    if "error" in query:
        raise SpikeError("Blink's callback reports that sign-in was not completed")
    if len(query.get("state", [])) != 1 or not secrets.compare_digest(
        query["state"][0], state
    ):
        raise SpikeError("the callback belongs to a different sign-in; start again")
    if len(query.get("code", [])) != 1 or not query["code"][0]:
        raise SpikeError("the callback address carries no authorization code")
    return query["code"][0]
