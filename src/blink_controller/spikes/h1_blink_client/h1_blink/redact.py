"""Redaction for everything this spike saves or prints.

Two layers, because either one alone leaks:

1. By key. A JSON document is walked twice. The first pass collects every value
   stored under a key that names an identifier, serial number, secret, address
   or name. The second pass replaces those values wherever they occur, also
   inside other strings (a thumbnail path carries the account id, a relay
   address carries the camera serial).
2. By shape. Whatever is left is matched against patterns: URLs, bearer tokens,
   e-mail, IPv4, MAC, UUID, long opaque strings, serial-like groups.

Kept on purpose, because the H1 report needs them: firmware versions, product
types, status and battery values, signal figures, timestamps, time zone.
Names are replaced by default; `keep_names=True` keeps them.
"""

from __future__ import annotations

import logging
import re
from typing import Any

_SECRET_PARTS = frozenset({
    "token", "tokens", "secret", "secrets", "password", "passwd", "authorization",
    "auth", "key", "keys", "csrf", "cookie", "cookies", "verifier", "challenge",
    "credential", "credentials", "pin", "otp", "signature", "bearer",
})
_SERIAL_PARTS = frozenset({
    "serial", "serials", "sn", "mac", "imei", "uuid", "guid", "hardware", "identifier",
    "identifiers",
})
_ADDRESS_PARTS = frozenset({
    "email", "mail", "phone", "mobile", "address", "addr", "ip", "ipv4", "ipv6",
    "ssid", "bssid", "lat", "latitude", "lon", "lng", "longitude", "street", "city",
    "postcode", "postal", "zip", "host", "hostname", "username", "login", "domain",
})
_VERSION_PARTS = frozenset({"version", "fw", "firmware", "revision", "build"})
_ID_EXACT = frozenset({"id", "ids", "account", "accounts"})

_CAMEL = re.compile(r"(?<=[a-z0-9])(?=[A-Z])")
_URL = re.compile(r"(?i)\b(immis|rtsps?|https?|wss?|immedia-blink)://[^\s\"'<>]+")
_BEARER = re.compile(r"(?i)\bbearer\s+[A-Za-z0-9._~+/=-]+")
_JWT = re.compile(r"\beyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{4,}")
_EMAIL = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
_MAC = re.compile(r"\b[0-9A-Fa-f]{2}(?:[:-][0-9A-Fa-f]{2}){5}\b")
_IPV4 = re.compile(r"(?<![\d.])(?:\d{1,3}\.){3}\d{1,3}(?![\d.])")
_UUID = re.compile(
    r"\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b"
)
_SERIAL_GROUPS = re.compile(r"\b[A-Z0-9]{4}(?:-[A-Z0-9]{4}){2,4}\b")
_SERIAL_BARE = re.compile(r"\b(?=[A-Z0-9]*\d)(?=[A-Z0-9]*[A-Z])[A-Z0-9]{11,20}\b")
_OPAQUE = re.compile(r"(?<![A-Za-z0-9_-])[A-Za-z0-9_-]{32,}(?![A-Za-z0-9_-])")
_HEX = re.compile(r"[0-9a-fA-F]+")
# Digit runs shorter than this are not replaced inside other strings: a 4-digit
# identifier would also rewrite every year in every timestamp.
_MIN_ID_DIGITS = 5
_PATH_ID = re.compile(r"(?<=/)\d{3,}(?=/|\?|$|[\s\"'])")
_PATH_ID_ANY = re.compile(r"(?<=/)\d+(?=/|\?|$)")
_KEPT_QUERY_KEYS = frozenset({"ts", "ext"})
_KEPT_DOMAINS = ("immedia-semi.com", "blink.com", "blinkforhome.com", "amazonaws.com")


def key_parts(key: str) -> list[str]:
    spaced = _CAMEL.sub("_", str(key))
    return [part for part in re.split(r"[^A-Za-z0-9]+", spaced.lower()) if part]


def classify(key: str) -> str | None:
    """'secret', 'serial', 'id', 'address', 'name' or None for a JSON key."""
    parts = key_parts(key)
    if not parts:
        return None
    if _SECRET_PARTS.intersection(parts):
        return "secret"
    if _SERIAL_PARTS.intersection(parts):
        return "serial"
    if parts[-1] in ("id", "ids") or "_".join(parts) in _ID_EXACT:
        return "id"
    if _ADDRESS_PARTS.intersection(parts):
        return "address"
    if parts[-1] == "name":
        return "name"
    return None


def _redact_opaque(match: re.Match[str]) -> str:
    """Only strings that look like tokens: all hex, or mixed case with digits.

    File names made by this tool are long too, but lower-case with separators.
    """
    text = match.group(0)
    mixed = (
        any(c.isupper() for c in text)
        and any(c.islower() for c in text)
        and any(c.isdigit() for c in text)
    )
    return "<opaque>" if mixed or _HEX.fullmatch(text) else text


def _redact_url(match: re.Match[str]) -> str:
    text = match.group(0)
    trailing = ""
    while text and text[-1] in ".,;)":
        trailing = text[-1] + trailing
        text = text[:-1]
    scheme, rest = text.split("://", 1)
    authority, slash, tail = rest.partition("/")
    path, question, query = tail.partition("?")
    if not slash:
        authority, question, query = authority.partition("?")
    host, colon, port = authority.rpartition(":") if ":" in authority else (authority, "", "")
    host = host.rsplit("@", 1)[-1]
    if _IPV4.fullmatch(host):
        shown = "<ipv4>"
    else:
        suffix = next((d for d in _KEPT_DOMAINS if host.lower().endswith("." + d)), None)
        shown = f"<host>.{suffix}" if suffix else "<host>"
    segments = []
    for segment in path.split("/") if slash else []:
        if "__IMDS_" in segment:
            segments.append("<conn>__IMDS_<serial>")
        elif segment.isdigit():
            segments.append("<id>")
        elif len(segment) >= 20 and re.fullmatch(r"[A-Za-z0-9_%.~-]+", segment):
            segments.append("<opaque>")
        else:
            segments.append(segment)
    pairs = []
    for pair in query.split("&") if question else []:
        name, equals, value = pair.partition("=")
        kept = name.lower() in _KEPT_QUERY_KEYS and (value.isdigit() or not value)
        pairs.append(f"{name}{equals}{value if kept else '<v>'}" if equals else name)
    out = f"{scheme}://{shown}{colon}{port}"
    if slash:
        out += "/" + "/".join(segments)
    if question:
        out += "?" + "&".join(pairs)
    return out + trailing


def scrub_patterns(text: str, *, versions: bool = False, free_text: bool = True) -> str:
    """Shape-based redaction. `versions` protects dotted numbers such as 10.61.2.1."""
    text = _URL.sub(_redact_url, text)
    text = _BEARER.sub("Bearer <token>", text)
    text = _JWT.sub("<jwt>", text)
    text = _EMAIL.sub("<email>", text)
    text = _MAC.sub("<mac>", text)
    text = _UUID.sub("<uuid>", text)
    if not versions:
        text = _IPV4.sub("<ipv4>", text)
    text = _SERIAL_GROUPS.sub("<serial>", text)
    text = _OPAQUE.sub(_redact_opaque, text)
    if text.startswith("/"):
        text = _PATH_ID_ANY.sub("<id>", text)
    else:
        text = _PATH_ID.sub("<id>", text)
    if free_text:
        text = _SERIAL_BARE.sub("<serial>", text)
    return text


class Redactor:
    """Redacts one or more related documents with stable pseudonyms."""

    def __init__(self, *, keep_names: bool = False) -> None:
        self.keep_names = keep_names
        # Sensitive value -> replacement. Values in `_known` are replaced wherever
        # they occur. Names are replaced only under name keys: a camera called
        # "Online" must not rewrite every status field.
        self._known: dict[str, str] = {}
        self._names: dict[str, str] = {}
        self._counters: dict[str, int] = {}

    # ---------------------------------------------------------------- learning
    def learn(self, value: Any, kind: str) -> str | None:
        """Register a sensitive scalar; returns its replacement."""
        if value is None or isinstance(value, bool):
            return None
        text = str(value)
        if text == "":
            return None
        if kind == "name" and self.keep_names:
            return None
        table = self._names if kind == "name" else self._known
        if text in table:
            return table[text]
        if kind in ("secret", "address"):
            replacement = "<redacted>" if kind == "secret" else "<address>"
        else:
            self._counters[kind] = self._counters.get(kind, 0) + 1
            replacement = f"<{kind}-{self._counters[kind]}>"
        table[text] = replacement
        return replacement

    def _collect(self, node: Any, kind: str | None) -> None:
        if isinstance(node, dict):
            for key, value in node.items():
                inherited = "secret" if kind == "secret" else classify(str(key))
                self._collect(value, inherited)
        elif isinstance(node, list):
            for item in node:
                self._collect(item, kind)
        elif kind is not None:
            self.learn(node, kind)

    # --------------------------------------------------------------- replacing
    def text(self, text: str, *, versions: bool = False, free_text: bool = True) -> str:
        """Redact a string: known values first (longest first), then patterns."""
        for value in sorted(self._known, key=len, reverse=True):
            if value not in text:
                continue
            replacement = self._known[value]
            if value.isdigit():
                if len(value) < _MIN_ID_DIGITS:
                    continue  # too short to tell an id from an ordinary number
                text = re.sub(rf"(?<!\d){re.escape(value)}(?!\d)", replacement, text)
            elif len(value) >= 3:
                text = text.replace(value, replacement)
        return scrub_patterns(text, versions=versions, free_text=free_text)

    def _walk(self, node: Any, key: str | None, kind: str | None) -> Any:
        if isinstance(node, dict):
            out = {}
            for child_key, value in node.items():
                shown_key = str(child_key)
                if shown_key.isdigit() and len(shown_key) >= 3:
                    shown_key = self.learn(shown_key, "id") or shown_key
                child_kind = "secret" if kind == "secret" else classify(str(child_key))
                out[shown_key] = self._walk(value, str(child_key), child_kind)
            return out
        if isinstance(node, list):
            return [self._walk(item, key, kind) for item in node]
        if node is None or isinstance(node, bool):
            return node
        if kind is not None:
            replacement = self.learn(node, kind)
            if replacement is not None:
                return replacement
        if isinstance(node, (int, float)):
            known = self._known.get(str(node))
            return known if known and len(str(node)) >= _MIN_ID_DIGITS else node
        if isinstance(node, str):
            versions = bool(key and _VERSION_PARTS.intersection(key_parts(key)))
            return self.text(node, versions=versions, free_text=False)
        return "<unreadable>"

    def document(self, node: Any) -> Any:
        self._collect(node, None)
        return self._walk(node, None, None)


class SecretRegistry:
    """Process-wide list of values that must never reach the console or a file."""

    def __init__(self) -> None:
        self._redactor = Redactor(keep_names=True)

    def reset(self) -> None:
        self._redactor = Redactor(keep_names=True)

    def add(self, value: Any, kind: str = "secret") -> None:
        self._redactor.learn(value, kind)

    def add_document(self, node: Any) -> None:
        """Learn the identifiers, serials, secrets and addresses of a raw reply."""
        self._redactor._collect(node, None)

    def scrub(self, text: str, *, free_text: bool = True) -> str:
        """`free_text=False` is for lines this tool composes itself: it skips the
        guess that any long upper-case word is a serial number."""
        return self._redactor.text(str(text), free_text=free_text)


REGISTRY = SecretRegistry()


class RedactingFilter(logging.Filter):
    """Applied to every log handler, so library messages are scrubbed too."""

    def filter(self, record: logging.LogRecord) -> bool:
        try:
            message = record.getMessage()
        except Exception:  # a library passed mismatched format arguments
            message = str(record.msg)
        record.msg = REGISTRY.scrub(message)
        record.args = None
        if record.exc_info:
            # Tracebacks can quote request addresses; the message is enough.
            record.exc_info = None
            record.exc_text = None
        return True
