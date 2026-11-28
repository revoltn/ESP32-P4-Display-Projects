"""The display's side of the device <-> hub contract, as plain blocking code.

This module is the executable reference for the firmware's uploader (``clip_upload.c``,
``hub_client.c``, ``hub_events.c``). It uses only what the firmware has: one HTTP request at a time
with a streamed body, and one WebSocket. Nothing here knows about the simulator around it.

Every request carries ``X-Device-Id`` and ``X-Api-Key``. Base path ``/api/v1``.

The upload of one clip (``upload_clip``):

1. CRC-32 of the whole file (zlib polynomial, the same as ``esp_rom_crc32_le`` with the usual
   init/final XOR), sent as 8 hex digits.
2. ``PUT /clips/{path}?offset=N`` with ``Upload-Length``, ``X-Clip-Crc32``, ``X-Volume``; the body
   is bytes N to the end.
3. The answer decides:
   - 201 filed, 200 already held: done.
   - 202 / 408 / 409: the hub's offset is in ``Upload-Offset``; continue from there.
   - 422: the complete clip failed a check. ``final`` true: give up on this file. Otherwise put it
     back in the queue and, next pass, read it from the card again and send from 0.
   - 503 / 507: the hub cannot take it now; try again later.
   - connection lost at any point: ``HEAD /clips/{path}`` tells where the hub got to; resume there.

The hub's offset is the only truth about progress. The display keeps none.
"""

from __future__ import annotations

import http.client
import json
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterator
from urllib.parse import quote, urlsplit

API = "/api/v1"
CHUNK = 8192  # the firmware's transfer chunk: bounds each SD lock hold
QUERY_BATCH = 50
NET_ERRORS = (OSError, http.client.HTTPException)


def crc32_file(path: Path) -> str:
    crc = 0
    with open(path, "rb") as fh:
        while chunk := fh.read(65536):
            crc = zlib.crc32(chunk, crc)
    return f"{crc & 0xFFFFFFFF:08x}"


def crc32_bytes(data: bytes) -> str:
    return f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"


@dataclass
class Answer:
    status: int
    headers: dict[str, str]
    body: Any = None

    @property
    def offset(self) -> int | None:
        value = self.headers.get("upload-offset")
        if value is None and isinstance(self.body, dict):
            value = self.body.get("offset")
        return int(value) if value is not None else None


@dataclass
class QueryAnswer:
    missing: list[str] = field(default_factory=list)
    partial: dict[str, int] = field(default_factory=dict)  # path -> offset to resume from
    rejected: dict[str, str] = field(default_factory=dict)  # path -> reason


@dataclass
class ClipState:
    offset: int
    length: int
    complete: bool


class ConnectionCut(ConnectionError):
    """Raised by the fault hook to end a request mid-body (simulator only)."""


class HubLink:
    """REST calls to the hub. One connection per request, as ``esp_http_client`` is used."""

    def __init__(self, base_url: str, device_id: str, key: str, *, timeout: float = 20.0) -> None:
        parts = urlsplit(base_url)
        if parts.scheme != "http" or not parts.hostname:
            raise ValueError("the hub address must look like http://host:port")
        self.host = parts.hostname
        self.port = parts.port or 80
        self.device_id = device_id
        self.key = key
        self.timeout = timeout

    # ---- plumbing ---------------------------------------------------------------------------------

    def _headers(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        headers = {"X-Device-Id": self.device_id, "X-Api-Key": self.key}
        headers.update(extra or {})
        return headers

    def _request(self, method: str, path: str, *, body: Any = None, headers: dict[str, str] | None = None, raw: bool = False) -> Answer:
        conn = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
        try:
            payload = None
            hdrs = self._headers(headers)
            if body is not None:
                payload = json.dumps(body).encode("utf-8")
                hdrs["Content-Type"] = "application/json"
            conn.request(method, API + path, body=payload, headers=hdrs)
            return self._read(conn, raw=raw)
        finally:
            conn.close()

    @staticmethod
    def _read(conn: http.client.HTTPConnection, *, raw: bool = False) -> Answer:
        response = conn.getresponse()
        data = response.read()
        headers = {k.lower(): v for k, v in response.getheaders()}
        body: Any = data
        if not raw:
            body = None
            if data and "json" in headers.get("content-type", ""):
                try:
                    body = json.loads(data)
                except ValueError:
                    body = None
        return Answer(response.status, headers, body)

    @staticmethod
    def _clip_url(path: str) -> str:
        return "/clips/" + quote(path, safe="/")

    # ---- registration and configuration -------------------------------------------------------------

    def register(self, *, firmware: str, hardware: str, capabilities: dict[str, Any], reset_reason: str) -> Answer:
        return self._request("POST", "/device/register", body={
            "firmware": firmware, "hardware": hardware, "capabilities": capabilities, "reset_reason": reset_reason,
        })

    def get_config(self, etag: str | None = None) -> Answer:
        """200 with ``{etag, version, system, device}``, or 304 when ``etag`` is still current."""
        return self._request("GET", "/device/config", headers={"If-None-Match": f'"{etag}"'} if etag else None)

    def patch_config(self, etag: str, patch: dict[str, Any]) -> Answer:
        """JSON merge patch over the GET document. 412 = someone else changed it: refetch, ask again."""
        return self._request("PATCH", "/device/config", body=patch, headers={"If-Match": f'"{etag}"'})

    # ---- clips --------------------------------------------------------------------------------------

    def query(self, volume: str, clips: list[tuple[str, int]]) -> QueryAnswer:
        """Ask in batches which clips the hub still needs. Not listed in the answer = held."""
        result = QueryAnswer()
        for start in range(0, len(clips), QUERY_BATCH):
            batch = clips[start : start + QUERY_BATCH]
            answer = self._request("POST", "/clips/query", body={
                "volume": volume, "clips": [{"path": p, "size": s} for p, s in batch],
            })
            if answer.status != 200 or not isinstance(answer.body, dict):
                raise http.client.HTTPException(f"clip query failed: {answer.status} {answer.body}")
            result.missing += answer.body.get("missing", [])
            result.partial.update({item["path"]: item["offset"] for item in answer.body.get("partial", [])})
            result.rejected.update({item["path"]: item["reason"] for item in answer.body.get("rejected", [])})
        return result

    def head(self, volume: str, path: str, size: int) -> ClipState | None:
        """Where is the hub with this clip? None = it has never seen it."""
        answer = self._request("HEAD", self._clip_url(path), headers={"X-Volume": volume, "Upload-Length": str(size)})
        if answer.status == 404:
            return None
        if answer.status != 200:
            raise http.client.HTTPException(f"clip state failed: {answer.status}")
        return ClipState(
            offset=int(answer.headers.get("upload-offset", "0")),
            length=int(answer.headers.get("upload-length", str(size))),
            complete=answer.headers.get("x-complete") == "1",
        )

    def put(
        self,
        volume: str,
        path: str,
        size: int,
        crc32: str,
        offset: int,
        chunks: Iterator[bytes],
        *,
        on_sent: Callable[[int], None] | None = None,
    ) -> Answer:
        """Send bytes ``offset``..end. ``on_sent(total_body_bytes)`` runs after every chunk."""
        conn = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
        try:
            conn.putrequest("PUT", API + self._clip_url(path) + f"?offset={offset}")
            for name, value in self._headers({
                "Content-Type": "video/mp4",
                "Content-Length": str(size - offset),
                "Upload-Length": str(size),
                "X-Clip-Crc32": crc32,
                "X-Volume": volume,
            }).items():
                conn.putheader(name, value)
            conn.endheaders()
            sent = 0
            try:
                for chunk in chunks:
                    conn.send(chunk)
                    sent += len(chunk)
                    if on_sent is not None:
                        on_sent(sent)
            except ConnectionCut:
                raise
            except OSError:
                # The hub answered early and closed (wrong offset, already held). Its answer may
                # still be readable; if it is not, the caller falls back to HEAD.
                pass
            return self._read(conn)
        finally:
            conn.close()

    # ---- cameras and stills ---------------------------------------------------------------------------

    def cameras(self) -> Answer:
        return self._request("GET", "/cameras")

    def still(self, camera: str, *, w: int = 640, h: int = 360, fit: str = "cover", rot: int = 0, q: int = 80, etag: str | None = None) -> Answer:
        """A tile-sized baseline JPEG. 304 when ``etag`` (from a ``still`` event) is what we hold."""
        headers = {"If-None-Match": f'"{etag}"'} if etag else None
        return self._request("GET", f"/cameras/{quote(camera)}/still?w={w}&h={h}&fit={fit}&rot={rot}&q={q}", headers=headers, raw=True)

    def events_url(self) -> str:
        return f"ws://{self.host}:{self.port}{API}/device/ws"


# ---- the upload of one clip ---------------------------------------------------------------------------


@dataclass
class UploadOutcome:
    result: str  # filed | held | requeue | failed | later
    attempts: int = 0
    resumed_from: list[int] = field(default_factory=list)  # offsets the upload continued from
    bytes_sent: int = 0
    detail: str = ""
    answer: Answer | None = None


def read_from(file: Path, offset: int, chunk: int = CHUNK) -> Iterator[bytes]:
    with open(file, "rb") as fh:
        fh.seek(offset)
        while data := fh.read(chunk):
            yield data


def upload_clip(
    link: HubLink,
    volume: str,
    path: str,
    file: Path,
    *,
    start_offset: int = 0,
    max_attempts: int = 6,
    body: Callable[[int], Iterator[bytes]] | None = None,
    crc32: str | None = None,
    on_sent: Callable[[int, int], None] | None = None,
    log: Callable[[str], None] = lambda text: None,
) -> UploadOutcome:
    """Upload one clip until the hub holds it, resuming after every interruption.

    ``body(offset)`` yields the bytes from ``offset``; by default they are read from ``file``.
    ``on_sent(attempt, total_body_bytes)`` is the simulator's hook for cutting the connection.
    """
    size = file.stat().st_size
    crc = crc32 or crc32_file(file)
    make_body = body or (lambda off: read_from(file, off))
    offset = start_offset
    out = UploadOutcome(result="failed")

    while out.attempts < max_attempts:
        out.attempts += 1
        attempt = out.attempts
        sent_before = out.bytes_sent
        sent_now = 0

        def count(total: int) -> None:
            nonlocal sent_now
            sent_now = total
            if on_sent is not None:
                on_sent(attempt, total)

        try:
            answer = link.put(volume, path, size, crc, offset, make_body(offset), on_sent=count)
        except NET_ERRORS as exc:
            out.bytes_sent = sent_before + sent_now
            log(f"    connection lost after {sent_now} bytes ({exc.__class__.__name__}); asking the hub where it got to")
            try:
                state = link.head(volume, path, size)
            except NET_ERRORS as exc2:
                out.result, out.detail = "later", f"hub unreachable: {exc2}"
                return out
            if state is not None and state.complete:
                out.result = "held"
                return out
            offset = state.offset if state is not None else 0
            out.resumed_from.append(offset)
            continue

        out.bytes_sent = sent_before + sent_now
        out.answer = answer
        if answer.status == 201:
            out.result = "filed"
            return out
        if answer.status == 200:
            out.result = "held"
            return out
        if answer.status in (202, 408, 409):
            offset = answer.offset or 0
            out.resumed_from.append(offset)
            log(f"    hub answered {answer.status}; continuing from {offset}")
            continue
        if answer.status == 422:
            final = bool(isinstance(answer.body, dict) and answer.body.get("final"))
            out.result = "failed" if final else "requeue"
            out.detail = (answer.body or {}).get("error", "rejected") if isinstance(answer.body, dict) else "rejected"
            return out
        if answer.status in (503, 507):
            out.result, out.detail = "later", f"hub answered {answer.status}"
            return out
        out.result, out.detail = "failed", f"hub answered {answer.status}: {answer.body}"
        return out

    out.detail = "too many attempts"
    return out


# ---- the events channel ---------------------------------------------------------------------------------


def status_message(*, uptime: int, usb_state: str, idle_s: int, free_mb: int, pending: int, uploaded: int, failed: int, rssi: int = -52) -> str:
    """The heartbeat (technical approach 4.3), sent every 30 s on the events channel."""
    return json.dumps({
        "t": "status",
        "uptime": uptime,
        "heap": {"int_free": 104000, "int_min": 88000, "dma_largest": 30000, "psram_free": 15200000},
        "wifi": {"rssi": rssi},
        "usb": {"state": usb_state, "idle_s": idle_s},
        "sd": {"ok": True, "fs": "exfat", "free_mb": free_mb},
        "clips": {"pending": pending, "uploaded": uploaded, "failed": failed},
        "live": {"active": False},
    })


def connect_events(link: HubLink):
    """The events WebSocket, to be used as ``with connect_events(link) as ws:``.

    Rules for the client (technical approach 4.4): the first message (``hello``) must arrive within
    10 s, see ``read_hello``; close after 120 s without any message; reconnect with back-off
    1, 2, 5, 10, 30 s.
    """
    from websockets.sync.client import connect  # imported here so REST-only users need no websockets

    return connect(
        link.events_url(),
        additional_headers={"X-Device-Id": link.device_id, "X-Api-Key": link.key},
        open_timeout=link.timeout,
        proxy=None,
    )


def read_hello(ws, timeout: float = 10.0) -> dict[str, Any]:
    """The hub's first message: ``{"t":"hello","ts":...,"hub_version":...,"config_etag":...,"blink":...}``."""
    hello = json.loads(ws.recv(timeout=timeout))
    if hello.get("t") != "hello":
        raise ValueError(f"expected hello, got {hello.get('t')!r}")
    return hello
