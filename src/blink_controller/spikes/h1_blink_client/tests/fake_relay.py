"""A stand-in for Blink's live-view relay ("IMMIS") on 127.0.0.1, with TLS.

Wire layout as both libraries implement it: the client sends a 122-byte auth
header, then both sides exchange frames of [1-byte type][4-byte sequence]
[4-byte length][payload]. Type 0x00 carries MPEG-TS, 0x06 is START, 0x07 STOP,
0x0A keep-alive, 0x12 latency statistics.
"""

from __future__ import annotations

import asyncio
import contextlib
import ssl
import struct

HEADER = struct.Struct(">BII")
AUTH = struct.Struct(">II16sIBBI64sI16sI")


class FakeRelay:
    def __init__(
        self,
        authority,
        *,
        hostname: str = "relay.immedia-semi.com",
        payload: bytes = b"",
        frame_bytes: int = 188 * 7,
        send_start: bool = True,
        require_token: bool = False,
        first_delay_s: float = 0.0,
        interval_s: float = 0.0,
        repeat: bool = False,
        close_when_sent: bool = False,
    ) -> None:
        self.hostname = hostname
        self.payload = payload
        self.frame_bytes = frame_bytes
        self.send_start = send_start
        self.require_token = require_token
        self.first_delay_s = first_delay_s
        self.interval_s = interval_s
        self.repeat = repeat
        self.close_when_sent = close_when_sent
        self.auth_headers: list[bytes] = []
        self.client_frames: list[tuple[int, int, bytes]] = []
        self.connections = 0
        self.closed = asyncio.Event()
        self.port = 0
        self._server: asyncio.base_events.Server | None = None
        certificate = authority.issue_cert(hostname, "127.0.0.1")
        self._context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        certificate.configure_cert(self._context)

    async def start(self) -> None:
        self._server = await asyncio.start_server(
            self._handle, "127.0.0.1", 0, ssl=self._context
        )
        self.port = self._server.sockets[0].getsockname()[1]

    async def stop(self) -> None:
        if self._server:
            self._server.close()
            with contextlib.suppress(Exception):
                await asyncio.wait_for(self._server.wait_closed(), 2)

    def url(self, serial: str = "G8T1TEST00000001", *, by_name: bool = False) -> str:
        host = f"{self.hostname}:443" if by_name else f"127.0.0.1:{self.port}"
        return f"immis://{host}/CONNTEST00001__IMDS_{serial}?client_id=4242"

    # what the client sent --------------------------------------------------
    def auth_fields(self, index: int = -1) -> dict:
        fields = AUTH.unpack(self.auth_headers[index])
        return {
            "serial": fields[2].rstrip(b"\0").decode(),
            "client_id": fields[3],
            "token": fields[7].rstrip(b"\0").decode(),
            "connection": fields[9].rstrip(b"\0").decode(),
        }

    def frame_types(self) -> list[int]:
        return [kind for kind, _, _ in self.client_frames]

    # server side -----------------------------------------------------------
    async def _read_client(self, reader: asyncio.StreamReader) -> None:
        with contextlib.suppress(asyncio.IncompleteReadError, ConnectionError, OSError):
            while True:
                kind, sequence, size = HEADER.unpack(await reader.readexactly(HEADER.size))
                body = await reader.readexactly(size) if size else b""
                self.client_frames.append((kind, sequence, body))

    async def _handle(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        self.connections += 1
        listener = None
        try:
            self.auth_headers.append(await reader.readexactly(AUTH.size))
            listener = asyncio.create_task(self._read_client(reader))
            if self.require_token and not self.auth_fields()["token"]:
                return  # hang up, as the real relay is reported to do
            if self.send_start:
                writer.write(HEADER.pack(0x06, 0, 0))
            await writer.drain()
            if self.first_delay_s:
                await asyncio.sleep(self.first_delay_s)
            sequence = 0
            while True:
                for offset in range(0, len(self.payload), self.frame_bytes):
                    chunk = self.payload[offset : offset + self.frame_bytes]
                    sequence += 1
                    writer.write(HEADER.pack(0x00, sequence, len(chunk)) + chunk)
                    await writer.drain()
                    await asyncio.sleep(self.interval_s)
                if not self.repeat:
                    break
            if not self.close_when_sent:
                await listener  # stay open until the client leaves
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            pass
        finally:
            if listener:
                listener.cancel()
                with contextlib.suppress(BaseException):
                    await listener
            writer.close()
            self.closed.set()
