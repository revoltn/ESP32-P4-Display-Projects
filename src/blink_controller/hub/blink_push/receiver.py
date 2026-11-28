"""The connection to Google's push service (MCS), and what comes out of it.

Adapted from madmachinations/blink "Blink Live" (MIT, see NOTICE), ``blink_live_client/push.py`` at
commit ef2a7fd3963e69c965ffb5c419e6a08cb7d83179. Changes: no Blink client (the hub binds the token to
Blink and sends receipts itself), results go out through an ``emit`` callback as small dicts, the
receipt worker and the device matching are gone, and the endpoints are injectable so tests run against
a loopback stand-in.

Messages ``emit`` is given:

    {"t": "status", "state": "registering|connecting|connected|reconnecting|error", "detail": str, "failures": int}
    {"t": "token", "token": str}                       # the FCM registration token; the hub keeps it in memory
    {"t": "push", "id": str, "dup": bool, "reject": str | None, "received": float,
     "category", "event_type", "kind", "sent", "camera": {...}, "account_id", "tier", "receipt": {...} | None}
"""

from __future__ import annotations

import asyncio
import hashlib
import logging
import ssl
import time
from collections.abc import Callable
from typing import Any

import aiohttp

from .payload import payload_fields, reduce
from .proto import fields, frame, integer, login_request, number, read_frame, stream_ack, string
from .registration import ANDROID_PACKAGE, FIREBASE_SENDER, Endpoints, PushError, PushRegistration
from .state import StateStore

log = logging.getLogger(__name__)

MAX_RECENT = 1000
HEARTBEAT_SECONDS = 600
HEARTBEAT_TIMEOUT = 60
RENEW_SECONDS = 86400


class PushLoginRejected(PushError):
    """Google rejected the Android transport identity."""


class Receiver:
    def __init__(
        self,
        store: StateStore,
        emit: Callable[[dict[str, Any]], None],
        *,
        endpoints: Endpoints | None = None,
        session: aiohttp.ClientSession | None = None,
        sleep: Callable[[float], Any] = asyncio.sleep,
    ) -> None:
        self.store = store
        self.emit = emit
        self.endpoints = endpoints or Endpoints()
        self.state: dict = store.load()
        self._session = session
        self._own_session = session is None
        self._sleep = sleep
        self.registration: PushRegistration | None = None
        self.status = "stopped"
        self.pushes = 0
        self._task: asyncio.Task | None = None
        self._reader: asyncio.StreamReader | None = None
        self._writer: asyncio.StreamWriter | None = None
        self._write_lock = asyncio.Lock()
        self._heartbeat_ack = asyncio.Event()
        self._stream_id = 0
        self._interval: float = HEARTBEAT_SECONDS
        self._token_sent: str | None = None

    # ---- lifecycle ----------------------------------------------------------------------------

    def start(self) -> asyncio.Task:
        if self._task is None:
            self._task = asyncio.create_task(self._run(), name="push-receiver")
        return self._task

    async def close(self) -> None:
        if self._task is not None:
            self._task.cancel()
            await asyncio.gather(self._task, return_exceptions=True)
            self._task = None
        await self._disconnect()
        if self._own_session and self._session is not None:
            await self._session.close()
            self._session = None
        self._status("stopped")

    def _status(self, value: str, detail: str = "", failures: int = 0) -> None:
        self.status = value
        self.emit({"t": "status", "state": value, "detail": detail[:160], "failures": failures})

    async def _save(self, value: dict) -> None:
        await asyncio.to_thread(self.store.save, value)

    # ---- the loop -----------------------------------------------------------------------------

    async def _run(self) -> None:
        if self._session is None:
            self._session = aiohttp.ClientSession(cookie_jar=aiohttp.DummyCookieJar())
        self.registration = PushRegistration(self._session, self.state, self._save, self.endpoints)
        failures = 0
        reset_android = False
        while True:
            connected_at = None
            detail = ""
            try:
                self._status("registering", failures=failures)
                await self.registration.ensure(reset_android=reset_android)
                reset_android = False
                token = self.state.get("fcm_token")
                if token and token != self._token_sent:
                    self._token_sent = token
                    self.emit({"t": "token", "token": token})
                self._status("connecting", failures=failures)
                await self._connect()
                connected_at = time.monotonic()
                # Renew registration daily even when the socket remains healthy.
                async with asyncio.timeout(RENEW_SECONDS):
                    await self._listen()
            except asyncio.CancelledError:
                raise
            except TimeoutError:
                # The daily renewal (or a stuck connect): start the loop again at once.
                detail = "renewal or connect timeout"
                if connected_at is not None and time.monotonic() - connected_at >= RENEW_SECONDS - 5:
                    failures = 0
                    continue
                failures += 1
            except PushLoginRejected as error:
                detail = str(error)
                reset_android = True
                failures += 1
            except PushError as error:
                detail = str(error)
                if connected_at is not None and time.monotonic() - connected_at >= 60:
                    failures = 0
                failures += 1
            except (OSError, EOFError, ValueError, TypeError, KeyError) as error:
                # Only the kind of error: a message could carry an address or a value.
                detail = type(error).__name__
                if connected_at is not None and time.monotonic() - connected_at >= 60:
                    failures = 0
                failures += 1
            finally:
                await self._disconnect()
            self._status("error" if failures >= 5 else "reconnecting", detail, failures)
            await self._sleep(min(300, 2 ** min(failures, 8)))

    async def _connect(self) -> None:
        ep = self.endpoints
        context = await asyncio.to_thread(ssl.create_default_context) if ep.mcs_tls else None
        async with asyncio.timeout(30):
            reader, self._writer = await asyncio.open_connection(
                ep.mcs_host, ep.mcs_port, ssl=context, server_hostname=ep.mcs_host if ep.mcs_tls else None
            )
            self._reader = reader
            await self._send(b"\x29" + frame(2, login_request(self.state)))
            if (await reader.readexactly(1))[0] not in (38, 41):
                raise ValueError("Unsupported MCS version")
            tag, data = await read_frame(reader)
            if tag != 3:
                raise ValueError("Missing MCS login response")
            response = fields(data)
            if response.get(3) and integer(fields(response[3][-1]), 1):
                raise PushLoginRejected("MCS login rejected")
            self._stream_id = integer(response, 5)
            self._interval = HEARTBEAT_SECONDS
            if response.get(7):
                interval = integer(fields(response[7][-1]), 3)
                if interval > 0:
                    self._interval = max(1, min(HEARTBEAT_SECONDS, interval / 1000))
            self._heartbeat_ack.clear()
            self._status("connected")

    async def _disconnect(self) -> None:
        writer, self._writer = self._writer, None
        if writer:
            writer.close()
            try:
                async with asyncio.timeout(5):
                    await writer.wait_closed()
            except (OSError, TimeoutError):
                pass

    async def _send(self, data: bytes) -> None:
        async with self._write_lock:
            if self._writer is None:
                raise PushError("MCS disconnected")
            self._writer.write(data)
            async with asyncio.timeout(30):
                await self._writer.drain()

    async def _listen(self) -> None:
        tasks = [asyncio.create_task(self._read()), asyncio.create_task(self._heartbeat())]
        try:
            done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for task in done:
                task.result()
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    async def _heartbeat(self) -> None:
        while True:
            await self._sleep(self._interval)
            self._heartbeat_ack.clear()
            await self._send(frame(0, number(2, self._stream_id)))
            # Only an inbound heartbeat acknowledgement satisfies this deadline.
            async with asyncio.timeout(HEARTBEAT_TIMEOUT):
                await self._heartbeat_ack.wait()

    async def _read(self) -> None:
        assert self._reader is not None
        while True:
            # A peer cannot keep a partial frame alive indefinitely.
            async with asyncio.timeout(self._interval + HEARTBEAT_TIMEOUT + 30):
                tag, data = await read_frame(self._reader)
            if tag == 0:
                await self._send(frame(1, number(2, self._stream_id)))
            elif tag == 1:
                self._heartbeat_ack.set()
            elif tag in (4, 10):
                raise PushError("MCS closed the connection")
            elif tag == 8:
                message = fields(data)
                await self._message(message)
                self._stream_id = max(self._stream_id, integer(message, 10))
                await self._send(frame(7, stream_ack(self._stream_id)))

    # ---- one push -----------------------------------------------------------------------------

    async def _message(self, message: dict) -> None:
        """Persist deduplication before reporting or acknowledging a push.

        This intentionally favours no replay over exactly-once delivery: a crash between the durable
        checkpoint and the hub's handling can lose one push.
        """
        try:
            payload = payload_fields(message)
        except (ValueError, TypeError, UnicodeError):
            payload = {}
        identity = string(message, 9) or string(message, 2) or payload.get("unique_id")
        if not isinstance(identity, str) or not identity or len(identity) > 4096:
            self.emit({"t": "push", "id": "", "dup": False, "reject": "invalid_event_identity", "received": time.time()})
            return
        event_id = hashlib.sha256(identity.encode()).hexdigest()
        recent = self.state.get("event_ids", [])
        duplicate = event_id in recent
        persistent_id = string(message, 9)
        ids = self.state.get("persistent_ids", [])
        # Work on a copy so failed persistence cannot suppress a redelivery.
        updated = {
            **self.state,
            "event_ids": list(dict.fromkeys([*recent, event_id]))[-MAX_RECENT:],
            "persistent_ids": list(dict.fromkeys([*ids, *([persistent_id] if persistent_id else [])]))[-MAX_RECENT:],
        }
        if not duplicate or (persistent_id and persistent_id not in ids):
            await self._save(updated)  # a failure here propagates: the connection restarts and Google redelivers
            self.state.update(updated)
        sender = string(message, 3)
        package = string(message, 5)
        reject = None
        if sender and sender != FIREBASE_SENDER:
            reject = "sender_mismatch"
        elif package and package not in (ANDROID_PACKAGE, "media", "motion"):
            reject = "package_mismatch"
        record = reduce(payload, message)
        record.update(t="push", id=event_id[:16], dup=duplicate, reject=reject, received=time.time())
        self.pushes += 1
        self.emit(record)
