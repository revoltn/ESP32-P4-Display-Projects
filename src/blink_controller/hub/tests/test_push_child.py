"""The push child (``blink_push``) against loopback stand-ins for Google's services.

Nothing here reaches Google or Blink: Firebase, the Android check-in, FCM registration and the MCS push
connection are all served from 127.0.0.1, and a fixture fails any test that resolves or connects to
anything else. Wire builders follow the madmachinations test (``tests/test_push.py``, MIT).
"""

from __future__ import annotations

import asyncio
import io
import json
import os
import re
import time
from pathlib import Path

import pytest
from aiohttp import web

from blink_push import payload, wire
from blink_push.proto import blob, fields, frame, number, read_frame
from blink_push.receiver import Receiver
from blink_push.registration import ANDROID_PACKAGE, FIREBASE_SENDER, Endpoints, PushError, is_google
from blink_push.state import StateStore

from blink_hub._vendor.blink_live_client.client import id_shape

from test_blink_cloud import no_outside_network  # noqa: F401  (autouse: nothing leaves the machine)

SRC = Path(__file__).resolve().parents[1] / "blink_push"


def message(event="button_press", *, identity="push-1", category="media", sent=None, **extra):
    data = {"event_type": event, "category": category, "account_id": "1", "tier": "prod",
            "camera_id": "700001", "network_id": "45001", **extra}
    return (
        blob(9, identity) + blob(3, FIREBASE_SENDER) + blob(5, ANDROID_PACKAGE)
        + number(18, int((time.time() if sent is None else sent) * 1000))
        + b"".join(blob(7, blob(1, k) + blob(2, str(v))) for k, v in data.items())
    )


# ---- pure parts ---------------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("category", "event", "expected"),
    [
        ("media", "button_press", "doorbell_press"),
        ("media", "pir", "camera_motion"),
        ("media", "cv_motion", "camera_motion"),
        ("motion", "cloud_motion", "camera_motion"),
        ("motion", "cam2sm_motion", "camera_motion"),
        ("media", "something_else", None),
        ("other", "button_press", None),
    ],
)
def test_classify(category, event, expected):
    assert payload.classify({"category": category, "event_type": event}) == expected


def test_reduce_keeps_a_fixed_set_of_short_fields_and_never_the_payload():
    msg = fields(message(secret_token="do-not-forward", note="x" * 500, return_receipt="true", unique_id="u-1"))
    reduced = payload.reduce(payload.payload_fields(msg), msg)
    assert reduced["kind"] == "doorbell_press"
    assert reduced["camera"] == {"network_id": "45001", "camera_id": "700001"}
    assert reduced["receipt"] == {"return_receipt": "true", "unique_id": "u-1", "account_id": "1", "tier": "prod"}
    assert reduced["sent"] == pytest.approx(time.time(), abs=5)
    text = json.dumps(reduced)
    assert "do-not-forward" not in text and "xxxx" not in text


def test_the_wire_framing_round_trips_and_refuses_bad_input():
    buf = io.BytesIO()
    wire.write_message(buf, {"t": "token", "token": "abc"})
    buf.seek(0)
    assert wire.read_message(buf) == {"t": "token", "token": "abc"}
    assert wire.read_message(buf) is None
    with pytest.raises(ValueError):
        wire.read_message(io.BytesIO((wire.MAX_FRAME_BYTES + 1).to_bytes(4, "big")))
    with pytest.raises(ValueError):
        wire.read_message(io.BytesIO(b"\x00\x00\x00\x02[]"))


def test_id_shapes_describe_without_revealing():
    assert id_shape("123456") == "digits, 6 chars"
    uuid = "3f1c2a8e-5b7d-4c11-9e0a-2b6d8f4c7a90"
    assert id_shape(uuid) == "digits+hex letters+hyphen, 36 chars, groups 8-4-4-4-12"
    assert id_shape("Xyz_9") == "digits+mixed-case letters+underscore, 5 chars, groups 3-1"
    assert id_shape("xyz_9") == "digits+lowercase+underscore, 5 chars, groups 3-1"
    assert id_shape("q z") == "lowercase+other characters, 3 chars"
    assert id_shape("") == "empty"
    for value in (uuid, "123456", "Xyz_9"):
        assert value not in id_shape(value)


def test_the_child_talks_to_google_only_and_never_imports_the_hub():
    assert all(is_google(h) for h in Endpoints().hosts())
    for source in SRC.glob("*.py"):
        text = source.read_text(encoding="utf-8")
        assert not re.search(r"^\s*(from|import)\s+blink_hub", text, re.M), source.name
        assert "immedia-semi" not in text and "blink.com" not in text, source.name


async def test_registration_refuses_a_host_that_is_not_its_endpoint(tmp_path):
    from blink_push.registration import PushRegistration

    class Boom:
        def post(self, *a, **k):
            raise AssertionError("must not be reached")

    reg = PushRegistration(Boom(), {}, lambda s: None)
    with pytest.raises(PushError, match="refused"):
        await reg._post("https://rest-prde.immedia-semi.com/x")


# ---- the receiver against loopback services -----------------------------------------------------------


class Google:
    """Firebase, check-in, FCM registration and an MCS port, all on 127.0.0.1."""

    def __init__(self) -> None:
        self.http_calls: list[str] = []
        self.pushes: list[bytes] = []  # frames to send on each connection, in order
        self.close_after_first_push_once = False
        self.connections = 0
        self.acks = 0
        self.logins: list[bytes] = []
        self.token = "fcm-token-for-tests-0001"
        self.register_reply: str | None = None
        self._runner: web.AppRunner | None = None
        self._mcs: asyncio.Server | None = None

    async def start(self) -> Endpoints:
        app = web.Application()

        async def fis(request):
            self.http_calls.append(request.path)
            return web.json_response({"refreshToken": "refresh-1", "authToken": {"token": "auth-1", "expiresIn": "3600s"}})

        async def checkin(request):
            self.http_calls.append(request.path)
            return web.Response(body=number(7, 1234567) + number(8, 7654321))

        async def register(request):
            self.http_calls.append(request.path)
            return web.Response(text=self.register_reply or f"token={self.token}")

        app.router.add_post("/fis/installations", fis)
        app.router.add_post("/checkin", checkin)
        app.router.add_post("/register", register)
        self._runner = web.AppRunner(app)
        await self._runner.setup()
        await web.TCPSite(self._runner, "127.0.0.1", 0).start()
        base = f"http://127.0.0.1:{self._runner.addresses[0][1]}"
        self._mcs = await asyncio.start_server(self._connection, "127.0.0.1", 0)
        port = self._mcs.sockets[0].getsockname()[1]
        return Endpoints(fis_root=f"{base}/fis", checkin_url=f"{base}/checkin", register_url=f"{base}/register",
                         mcs_host="127.0.0.1", mcs_port=port, mcs_tls=False)

    async def stop(self) -> None:
        if self._mcs:
            self._mcs.close()
        if self._runner:
            await self._runner.cleanup()

    async def _connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        self.connections += 1
        try:
            assert (await reader.readexactly(1)) == b"\x29"
            tag, data = await read_frame(reader)
            assert tag == 2
            self.logins.append(data)
            writer.write(b"\x29" + frame(3, number(5, 7)))
            await writer.drain()
            for i, push in enumerate(self.pushes):
                writer.write(frame(8, push))
                await writer.drain()
                if i == 0 and self.close_after_first_push_once and self.connections == 1:
                    await asyncio.sleep(0.2)
                    writer.close()
                    return
            while True:
                tag, _ = await read_frame(reader)
                if tag == 7:
                    self.acks += 1
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            writer.close()


@pytest.fixture
async def google():
    server = Google()
    server.endpoints = await server.start()
    yield server
    await server.stop()


async def fast_sleep(seconds: float) -> None:
    await asyncio.sleep(min(seconds, 0.02) if seconds < 100 else 3600)


async def until(predicate, timeout=5.0):
    end = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < end, "condition not met in time"
        await asyncio.sleep(0.01)


async def test_registers_connects_reports_pushes_and_acknowledges_after_saving(google, tmp_path, caplog):
    google.pushes = [
        message(identity="p-1", return_receipt="true", unique_id="u-1"),
        message(identity="p-1"),  # Google redelivers the same push
        message("pir", identity="p-2", camera_id="600001"),
    ]
    out: list[dict] = []
    store = StateStore(tmp_path / "push")
    receiver = Receiver(store, out.append, endpoints=google.endpoints, sleep=fast_sleep)
    with caplog.at_level("DEBUG"):
        receiver.start()
        await until(lambda: len([m for m in out if m["t"] == "push"]) == 3)
        await until(lambda: google.acks == 3)
        await receiver.close()
    token = [m for m in out if m["t"] == "token"]
    assert token == [{"t": "token", "token": google.token}]  # once
    states = [m["state"] for m in out if m["t"] == "status"]
    assert states[:3] == ["registering", "connecting", "connected"]
    pushes = [m for m in out if m["t"] == "push"]
    assert [(p["kind"], p["dup"]) for p in pushes] == [("doorbell_press", False), ("doorbell_press", True), ("camera_motion", False)]
    assert pushes[0]["receipt"]["unique_id"] == "u-1" and pushes[0]["camera"] == {"network_id": "45001", "camera_id": "700001"}
    assert pushes[0]["reject"] is None and pushes[0]["sent"] == pytest.approx(time.time(), abs=5)
    # credentials are stored, owner-only, and appear nowhere in the log
    saved = store.load()
    assert saved["fcm_token"] == google.token and saved["android_id"] == 1234567
    assert len(saved["event_ids"]) == 2
    if os.name != "nt":
        assert (store.path.stat().st_mode & 0o777) == 0o600
    for secret in (google.token, "refresh-1", "auth-1", "7654321"):
        assert secret not in caplog.text
    assert google.http_calls == ["/fis/installations", "/checkin", "/register"]


async def test_a_push_from_another_sender_is_reported_as_rejected(google, tmp_path):
    bad = blob(9, "x-1") + blob(3, "999") + blob(5, ANDROID_PACKAGE) + number(18, int(time.time() * 1000))
    google.pushes = [bad]
    out: list[dict] = []
    receiver = Receiver(StateStore(tmp_path / "push"), out.append, endpoints=google.endpoints, sleep=fast_sleep)
    receiver.start()
    await until(lambda: any(m["t"] == "push" for m in out))
    await receiver.close()
    assert [m["reject"] for m in out if m["t"] == "push"] == ["sender_mismatch"]


async def test_a_dropped_connection_reconnects_and_resumes_the_saved_registration(google, tmp_path):
    google.pushes = [message(identity="a-1")]
    google.close_after_first_push_once = True
    out: list[dict] = []
    receiver = Receiver(StateStore(tmp_path / "push"), out.append, endpoints=google.endpoints, sleep=fast_sleep)
    receiver.start()
    await until(lambda: google.connections >= 2 and receiver.status == "connected")
    await receiver.close()
    assert "reconnecting" in [m["state"] for m in out if m["t"] == "status"]
    assert len([m for m in out if m["t"] == "token"]) == 1  # no second token, no second registration
    assert google.http_calls.count("/register") == 1
    # the push seen before the drop is a duplicate when Google sends it again
    assert [m["dup"] for m in out if m["t"] == "push"] == [False, True]


async def test_a_refused_registration_is_an_error_with_a_plain_reason(google, tmp_path):
    google.register_reply = "Error=INVALID_SENDER"
    out: list[dict] = []
    receiver = Receiver(StateStore(tmp_path / "push"), out.append, endpoints=google.endpoints, sleep=fast_sleep)
    receiver.start()
    await until(lambda: any(m["t"] == "status" and m["state"] == "reconnecting" for m in out))
    await receiver.close()
    assert [m for m in out if m["t"] == "token"] == []
    detail = [m["detail"] for m in out if m["t"] == "status" and m["state"] == "reconnecting"][0]
    assert detail == "FCM registration rejected"
