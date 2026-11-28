"""The hub's Blink client against a stand-in on 127.0.0.1 (tests/fake_blink.py, from spike H1).

No test here reaches Blink or any other outside host: a fixture fails any test that resolves or
connects to anything but the loopback address.
"""

from __future__ import annotations

import asyncio
import ipaddress
import socket
import sys
import time
from urllib.parse import parse_qs, urljoin, urlsplit

import pytest
import pytest_asyncio
from yarl import URL

from blink_hub import blink_guard
from blink_hub._vendor.blink_live_client import BlinkClient as VendorClient
from blink_hub._vendor.blink_live_client.auth import REDIRECT
from blink_hub._vendor.blink_live_client.errors import BlinkError
from blink_hub.blink import BlinkUnavailable
from blink_hub.blink_cloud import BlinkCamera, CloudBlink
from blink_hub.hub import Hub
from blink_hub.server import HubServers

from conftest import Running, make_settings
from fake_blink import FakeBlink


class OutsideWorld(AssertionError):
    pass


def _loopback(host) -> bool:
    try:
        return ipaddress.ip_address(str(host).split("%", 1)[0]).is_loopback
    except ValueError:
        return host in ("localhost",)


@pytest.fixture(autouse=True)
def no_outside_network(monkeypatch):
    real_getaddrinfo = socket.getaddrinfo
    real_connect = socket.socket.connect

    def getaddrinfo(host, *args, **kwargs):
        if not _loopback(host):
            raise OutsideWorld(f"test tried to resolve {host!r}")
        return real_getaddrinfo(host, *args, **kwargs)

    def connect(self, address):
        if isinstance(address, tuple) and not _loopback(address[0]):
            raise OutsideWorld(f"test tried to connect to {address[0]!r}")
        return real_connect(self, address)

    monkeypatch.setattr(socket, "getaddrinfo", getaddrinfo)
    monkeypatch.setattr(socket.socket, "connect", connect)
    loops = [asyncio.selector_events.BaseSelectorEventLoop]
    if sys.platform == "win32":
        loops.append(asyncio.proactor_events.BaseProactorEventLoop)
    for cls in loops:
        real = cls.sock_connect

        def make(real):
            async def sock_connect(self, sock, address):
                if not _loopback(address[0] if isinstance(address, tuple) else address):
                    raise OutsideWorld(f"test tried to connect to {address!r}")
                return await real(self, sock, address)

            return sock_connect

        monkeypatch.setattr(cls, "sock_connect", make(real))


def _real_jpeg() -> bytes:
    import io

    from PIL import Image

    out = io.BytesIO()
    Image.new("RGB", (64, 36), (40, 90, 160)).save(out, "JPEG")
    return out.getvalue()


@pytest_asyncio.fixture
async def fake(monkeypatch):
    monkeypatch.setattr("fake_blink.JPEG", _real_jpeg())  # the hub decodes what it files
    server = FakeBlink()
    await server.start()
    monkeypatch.setattr("blink_hub._vendor.blink_live_client.auth.OAUTH_ROOT", server.root)
    yield server
    await server.stop()


def local_client_class(root: str) -> type[VendorClient]:
    class LocalClient(VendorClient):
        @property
        def root(self) -> str:
            return root

        def resource_url(self, path: str) -> str:
            url = urljoin(root + "/", path)
            if urlsplit(url).netloc != urlsplit(root).netloc:
                raise BlinkError("Refused media destination outside account REST origin")
            return url

    return LocalClient


@pytest_asyncio.fixture
async def make_cloud(tmp_path, fake):
    made: list[CloudBlink] = []

    async def make(**kwargs) -> CloudBlink:
        cloud = CloudBlink(tmp_path / "data" / "blink", poll_s=kwargs.pop("poll_s", 3600), client_class=local_client_class(fake.root),
                           allow_local=True, **kwargs)
        await cloud.start()
        made.append(cloud)
        return cloud

    yield make
    for cloud in made:
        await cloud.stop()


async def sign_in(cloud: CloudBlink) -> None:
    started = await cloud.login_start()
    state = parse_qs(urlsplit(started["url"]).query)["state"][0]
    await cloud.login_complete(f"{REDIRECT}?code=one-time-code&state={state}")


async def wait_for(predicate, timeout: float = 5.0) -> None:
    deadline = asyncio.get_running_loop().time() + timeout
    while not predicate():
        if asyncio.get_running_loop().time() > deadline:
            raise AssertionError("condition not met in time")
        await asyncio.sleep(0.02)


# ---- sign-in -------------------------------------------------------------------------------------


async def test_without_a_session_it_waits_for_a_person_and_sends_nothing(make_cloud, fake):
    cloud = await make_cloud()
    assert cloud.state == "needs_login"
    assert cloud.describe()["signed_in"] is False
    assert cloud.caps["snapshot"] is False
    started = await cloud.login_start()
    query = parse_qs(urlsplit(started["url"]).query)
    assert started["url"].startswith(fake.root + "/oauth/v2/authorize?")
    assert query["redirect_uri"] == [REDIRECT] and query["code_challenge_method"] == ["S256"]
    await asyncio.sleep(0.1)
    assert fake.requests == []  # starting a sign-in sends nothing; the person's browser does


async def test_sign_in_reads_the_cameras_and_saves_a_private_session(make_cloud, fake, tmp_path):
    seen: list[list[BlinkCamera]] = []
    states: list[str] = []
    cloud = await make_cloud(on_state=states.append, on_cameras=seen.append)
    await sign_in(cloud)
    assert cloud.state == "ok" and states[-1] == "ok"
    names = {c.name: c for c in seen[-1]}
    assert set(names) == {"Driveway", "Back Yard", "Side Gate", "Front Door"}
    assert names["Front Door"].kind == "doorbell" and names["Driveway"].battery == "ok"
    d = cloud.describe()
    assert d["signed_in"] is True and d["caps"]["snapshot"] is True
    assert d["sync_modules"] == [{"name": "Hallway Module", "online": True, "local_storage": "active"}]
    saved = (tmp_path / "data" / "blink" / "session.json").read_text()
    assert "refresh-1" in saved and "password" not in saved.lower()
    if sys.platform != "win32":
        assert (tmp_path / "data" / "blink" / "session.json").stat().st_mode & 0o077 == 0
    assert fake.token_calls[0]["grant_type"] == "authorization_code"


@pytest.mark.parametrize(
    "paste, reason",
    [
        ("https://example.com/?code=x&state=y", "bad_callback"),
        ("not an address", "bad_callback"),
        (f"{REDIRECT}?error=access_denied&state=y", "sign_in_refused"),
    ],
)
async def test_a_wrong_paste_is_caught_before_anything_is_sent(make_cloud, fake, paste, reason):
    cloud = await make_cloud()
    await cloud.login_start()
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.login_complete(paste)
    assert caught.value.reason == reason
    assert fake.token_calls == []


async def test_a_paste_without_a_started_sign_in_is_refused(make_cloud, fake):
    cloud = await make_cloud()
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.login_complete(f"{REDIRECT}?code=x&state=y")
    assert caught.value.reason == "no_sign_in"


async def test_the_pin_step(make_cloud, fake):
    fake.verification = {"client": True}
    cloud = await make_cloud()
    await sign_in(cloud)
    assert cloud.state == "needs_login" and cloud.describe()["verification"] == "client"
    await cloud.verification_send()
    assert fake.pins_sent == 1
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.verification_submit("000000")
    assert caught.value.reason == "bad_pin"
    await cloud.verification_submit("123456")
    assert cloud.state == "ok" and cloud.describe()["verification"] is None


async def test_the_sign_in_brake(make_cloud, fake):
    cloud = await make_cloud()
    for _ in range(4):
        await cloud.login_start()
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.login_start()
    assert caught.value.reason == "too_many_attempts"
    assert cloud.describe()["sign_ins_left_this_hour"] == 0


async def test_a_saved_session_resumes_after_a_restart(make_cloud, fake):
    first = await make_cloud()
    await sign_in(first)
    await first.stop()
    second = await make_cloud(poll_s=1)
    await wait_for(lambda: second.state == "ok")
    assert len(second.cameras()) == 4


async def test_a_refused_session_waits_for_a_person_and_never_signs_in_by_itself(make_cloud, fake):
    first = await make_cloud()
    await sign_in(first)
    await first.stop()
    fake.valid_access = set()  # Blink forgets the access token ...
    fake.token_status = 400  # ... and refuses the refresh token
    second = await make_cloud(poll_s=1)
    await wait_for(lambda: second.state == "needs_login")
    await asyncio.sleep(1.5)
    grants = [c["grant_type"] for c in fake.token_calls]
    assert grants.count("authorization_code") == 1  # only the person's sign-in
    assert second.describe()["signed_in"] is True  # the session file is kept for a later look


async def test_sign_out_forgets_the_session(make_cloud, fake, tmp_path):
    cloud = await make_cloud()
    await sign_in(cloud)
    await cloud.logout()
    assert cloud.state == "needs_login" and cloud.describe()["signed_in"] is False
    assert not (tmp_path / "data" / "blink" / "session.json").exists()


async def test_odd_ids_from_blink_skip_one_row_not_the_whole_read(make_cloud, fake, caplog):
    # Seen on the first real sign-in (2026-11-21): "Invalid remote identifier" failed the whole read.
    fake.client_id_header = "3f1c2a8e-5b7d-4c11-9e0a-2b6d8f4c7a90"
    fake.homescreen["doorbells"].append({**fake.homescreen["doorbells"][0], "id": 700002, "network_id": None, "name": "Odd"})
    fake.homescreen["sync_modules"].append({**fake.homescreen["sync_modules"][0], "id": "sm-x"})
    cloud = await make_cloud()
    with caplog.at_level("WARNING"):
        await sign_in(cloud)
    assert cloud.state == "ok"
    assert {c.name for c in cloud.cameras()} == {"Driveway", "Back Yard", "Side Gate", "Front Door"}
    text = caplog.text
    assert "skipped a doorbells row: network_id is not a plain number (missing)" in text
    assert "skipped a sync_modules row: id is not a plain number (str of 4 characters)" in text
    assert "sm-x" not in text and "3f1c2a8e" not in text  # shapes only, never values


# ---- snapshots ---------------------------------------------------------------------------------


async def test_snapshot_waits_for_a_new_picture(make_cloud, fake, monkeypatch):
    monkeypatch.setattr("blink_hub.blink_cloud.SNAPSHOT_REREAD_GAP_S", 0.01)
    cloud = await make_cloud()
    await sign_in(cloud)
    jpeg = await cloud.snapshot("Back Yard")
    assert jpeg.startswith(b"\xff\xd8")
    assert fake.count("POST", "/thumbnail") == 1


async def test_snapshot_refusals(make_cloud, fake):
    cloud = await make_cloud()
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.snapshot("Back Yard")
    assert caught.value.reason == "needs_login"
    await sign_in(cloud)
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.snapshot("Garage")
    assert caught.value.reason == "no_such_camera"


# ---- live view -----------------------------------------------------------------------------------


class _FakeWriter:
    def __init__(self) -> None:
        self.data = b""

    def write(self, data: bytes) -> None:
        self.data += data

    async def drain(self) -> None:
        pass

    def is_closing(self) -> bool:
        return False


class FakeRelay:
    """Stands in for the vendored ImmisStream (the real one needs Blink's TLS chain)."""

    made: list["FakeRelay"] = []
    refuse_real_token = False

    def __init__(self, url: str, serial: str, token: str = "") -> None:
        self.url, self.serial, self.token = url, serial, token
        self.writer = _FakeWriter()
        self.closed = False
        self.audio_config: bytes | None = None
        self.audio_config_event = asyncio.Event()
        self.kinds_seen: dict[int, int] = {}
        self.control: list[tuple[float, int, bytes]] = []
        self.control_total = 0
        FakeRelay.made.append(self)

    def arrive(self, message: bytes) -> None:
        """A control message from the camera, as the real reader records it."""
        self.control.append((time.monotonic(), message[0], message[:16]))
        self.control_total += 1

    async def __aenter__(self):
        return self

    async def packets(self):
        if FakeRelay.refuse_real_token and self.token:
            raise BlinkError("IMMIS stream ended or stalled")
        for _ in range(3):
            yield b"\x47" + bytes(187)
        await asyncio.Event().wait()

    async def close(self) -> None:
        self.closed = True


@pytest.fixture
def relay(monkeypatch):
    FakeRelay.made, FakeRelay.refuse_real_token = [], False
    monkeypatch.setattr("blink_hub.blink_cloud.ImmisStream", FakeRelay)
    return FakeRelay


async def test_live_view_uses_the_token_and_relay_serial_and_tears_down_in_order(make_cloud, fake, relay):
    from fake_blink import LIVEVIEW_TOKEN

    cloud = await make_cloud()
    await sign_in(cloud)
    assert cloud.caps["live"] is True
    upstream = await cloud.live_open("Back Yard")
    assert fake.count("POST", "/liveview") == 1
    packets = upstream.packets()
    got = [await anext(packets) for _ in range(3)]
    assert all(p[0] == 0x47 for p in got)
    made = relay.made[0]
    assert (made.serial, made.token) == ("G8T1TEST00000001", LIVEVIEW_TOKEN)  # B28 serial from the relay address, B27
    assert cloud.describe()["live_open"] == 1

    # B11: no snapshot while the Sync Module is busy with the live view.
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.snapshot("Back Yard")
    assert caught.value.reason == "live_busy"

    await packets.aclose()
    await upstream.close()
    await upstream.close()  # idempotent
    assert made.writer.data == bytes([0x07, 0, 0, 0, 1, 0, 0, 0, 0]) and made.closed  # B22: STOP, then close
    assert fake.count("POST", "/done") == 1
    assert cloud.describe()["live_open"] == 0


async def test_live_view_falls_back_to_the_empty_token_once_when_the_relay_refuses_it(make_cloud, fake, relay):
    relay.refuse_real_token = True
    cloud = await make_cloud()
    await sign_in(cloud)
    upstream = await cloud.live_open("Back Yard")
    packets = upstream.packets()
    assert (await anext(packets))[0] == 0x47
    assert [r.token != "" for r in relay.made] == [True, False]
    assert upstream.token_used == "empty"
    await packets.aclose()
    await upstream.close()


async def test_live_view_refusals(make_cloud, fake, relay):
    cloud = await make_cloud()
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.live_open("Back Yard")
    assert caught.value.reason == "needs_login"
    await sign_in(cloud)
    fake.liveview_status = 409
    with pytest.raises(BlinkUnavailable) as caught:
        await cloud.live_open("Back Yard")
    assert caught.value.reason == "blink_refused" and "busy" in str(caught.value)
    assert cloud.describe()["live_open"] == 0


async def test_talk_uses_blinkpy_pr_1303_framing_on_the_live_relay(make_cloud, fake, relay):
    cloud = await make_cloud()
    await sign_in(cloud)
    assert cloud.caps["talk"] is True
    upstream = await cloud.live_open("Back Yard")
    with pytest.raises(BlinkUnavailable) as caught:  # no relay connection yet: nothing to write to
        await upstream.talk_start(0.1)
    assert caught.value.reason == "talk_unavailable"

    packets = upstream.packets()
    await anext(packets)
    made = relay.made[0]
    assert made.writer.data == b""

    # No answer from the camera: start-audio is sent, the call returns None after the wait.
    assert await upstream.talk_start(0.05) is None
    assert made.writer.data == bytes([0x17, 0, 0, 0, 3, 0, 0, 0, 0])

    # A 0x0C from before the start (the camera sends one at session start) is not an answer ...
    config = bytes([0x0C, 0xA0, 0, 0, 3, 0, 0, 0, 0])
    made.arrive(config)
    made.writer.data = b""
    assert await upstream.talk_start(0.05) is None
    # ... one that arrives after it is, and so is a 0x18; anything else is not.
    made.writer.data = b""

    async def answer(*messages: bytes) -> None:
        await asyncio.sleep(0.05)
        for message in messages:
            made.arrive(message)

    task = asyncio.create_task(answer(bytes([0x13, 0, 0, 0, 1, 0, 0, 0, 0]), config))
    assert await upstream.talk_start(1.0) == config
    await task
    state = bytes([0x18, 0, 0, 0, 4, 0, 0, 0, 0])
    task = asyncio.create_task(answer(state))
    assert await upstream.talk_start(1.0) == state
    await task
    total, seen = upstream.talk_observed(0)
    assert total == 4 and [kind for _, kind, _ in seen] == [0x0C, 0x13, 0x0C, 0x18]
    assert upstream.talk_observed(3)[1][0][1] == 0x18 and upstream.talk_observed(4) == (4, [])

    made.writer.data = b""
    await upstream.talk_send(b"\xff\xf1AAA")
    await upstream.talk_send(b"\xff\xf1BB")
    assert made.writer.data == (bytes([0x05]) + (100001).to_bytes(4, "big") + (5).to_bytes(4, "big") + b"\xff\xf1AAA"
                                + bytes([0x05]) + (100002).to_bytes(4, "big") + (4).to_bytes(4, "big") + b"\xff\xf1BB")
    # talk.py's own messages go out as built; audio ones are counted.
    made.writer.data = b""
    audio = bytes([0x05, 0, 0, 0x16, 0x80, 0, 0, 0, 2]) + b"\xff\xf1"
    await upstream.talk_raw(audio)
    await upstream.talk_raw(bytes([0x12, 0, 0, 3, 0xE8, 0, 0, 0, 0]))
    assert made.writer.data == audio + bytes([0x12, 0, 0, 3, 0xE8, 0, 0, 0, 0])
    made.writer.data = b""
    await upstream.talk_stop()
    assert made.writer.data == bytes([0x17, 0, 0, 0, 4, 0, 0, 0, 0])
    made.kinds_seen[0x12] = 3
    diag = upstream.talk_diagnostics()
    assert diag["frames"] == 3 and diag["bytes"] == 11 and diag["last_sequence"] == 5760
    assert diag["start_commands"] == 4 and diag["other_message_types"] == {"0x12": 3}

    await packets.aclose()
    await upstream.close()
    with pytest.raises(BlinkUnavailable):
        await upstream.talk_send(b"\xff\xf1CC")
    with pytest.raises(BlinkUnavailable):
        await upstream.talk_raw(audio)
    await upstream.talk_stop()  # never raises
    # After the close the log can still say what the relay sent (the field log of 2026-11-28 could not).
    assert upstream.talk_diagnostics()["other_message_types"] == {"0x12": 3}
    assert upstream.talk_observed(0)[0] == 4


async def test_the_relay_reader_takes_the_audio_config_as_nine_bytes_without_a_payload():
    from blink_hub._vendor.blink_live_client.immis import ImmisStream

    stream = ImmisStream("immis://8.8.8.8:443/CONNTEST00001__IMDS_G8T1TEST00000001?client_id=4242", "G8T1TEST00000001")
    reader = asyncio.StreamReader()
    ts = b"\x47" + bytes(187)
    reader.feed_data(bytes([0x06]) + bytes(8))  # accepted
    reader.feed_data(bytes([0x0C, 0xA0, 0, 0, 3, 0, 0, 0, 0x10]))  # flags 0x10: not a length
    reader.feed_data(bytes([0x12, 0, 0, 3, 0xE8, 0, 0, 0, 2]) + b"\x00\x00")  # something else, skipped
    reader.feed_data(bytes([0x00, 0, 0, 0, 1, 0, 0, 0, 188]) + ts)
    reader.feed_eof()
    stream.reader = reader
    packets = stream.packets()
    assert await anext(packets) == ts
    assert stream.audio_config == bytes([0x0C, 0xA0, 0, 0, 3, 0, 0, 0, 0x10]) and stream.audio_config_event.is_set()
    assert stream.kinds_seen == {0x12: 1}
    # Talk diagnostics: every control message with its arrival time and first 16 bytes, 0x0C included.
    assert stream.control_total == 2
    assert [(kind, head) for _, kind, head in stream.control] == [
        (0x0C, bytes([0x0C, 0xA0, 0, 0, 3, 0, 0, 0, 0x10])),
        (0x12, bytes([0x12, 0, 0, 3, 0xE8, 0, 0, 0, 2, 0, 0])),
    ]
    with pytest.raises(BlinkError):
        await anext(packets)


async def test_blink_ending_the_live_command_is_noticed(make_cloud, fake, relay, monkeypatch):
    cloud = await make_cloud()
    await sign_in(cloud)
    fake.liveview_extra = {"polling_interval": 1}
    fake.live_command_ends_after_polls = 2
    upstream = await cloud.live_open("Back Yard")
    assert await asyncio.wait_for(upstream.ended(), 10) == "blink_ended"
    await upstream.close()


# ---- the request guard ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    "method, url",
    [
        ("GET", "https://example.com/api/v1/x"),
        ("GET", "http://rest-prde.immedia-semi.com/api/v1/users/info"),
        ("POST", "https://rest-prde.immedia-semi.com/api/v4/clients/1/update"),
        ("POST", "https://rest-prde.immedia-semi.com/api/v1/accounts/1/networks/2/sync_modules/3/local_storage/manifest/request"),
        ("POST", "https://rest-prde.immedia-semi.com/api/v1/accounts/1/networks/2/sync_modules/3/local_storage/format"),
        ("POST", "https://rest-prde.immedia-semi.com/accounts/1/networks/2/cameras/3/delete"),
        ("DELETE", "https://rest-prde.immedia-semi.com/api/v1/x"),
        ("POST", "https://api.oauth.blink.com/oauth/v2/signin"),
        ("GET", "http://127.0.0.1:9/api/v1/x"),
    ],
)
def test_the_guard_refuses(method, url):
    with pytest.raises(blink_guard.ForbiddenRequest):
        blink_guard.check_allowed(method, URL(url))


def test_the_guard_lets_blink_reads_and_commands_through():
    blink_guard.check_allowed("GET", URL("https://rest-prde.immedia-semi.com/api/v4/accounts/1/homescreen"))
    blink_guard.check_allowed("POST", URL("https://rest-prde.immedia-semi.com/accounts/1/networks/2/cameras/3/thumbnail"))
    blink_guard.check_allowed("POST", URL("https://api.oauth.blink.com/oauth/token"))


# ---- the hub around it ---------------------------------------------------------------------------


@pytest_asyncio.fixture
async def running_blink(tmp_path, fake, monkeypatch):
    monkeypatch.setattr("blink_hub.blink_cloud.SNAPSHOT_REREAD_GAP_S", 0.01)
    cloud = CloudBlink(tmp_path / "data" / "blink", poll_s=3600, client_class=local_client_class(fake.root), allow_local=True)
    servers = HubServers(Hub(make_settings(tmp_path), blink=cloud))
    await servers.start()
    try:
        yield Running(hub=servers.hub, servers=servers, tmp_path=tmp_path)
    finally:
        await servers.stop()


async def test_blink_cameras_join_the_camera_list_and_follow_renames(running_blink, fake):
    hub = running_blink.hub
    # A camera the display already knew from its clips; Blink calls it "Front Door".
    hub.config.camera_for_clip("FrontDoor")
    await sign_in(hub.blink)
    cams = {c.id: c for c in hub.config.doc.system.cameras}
    assert set(cams) == {"frontdoor", "driveway", "back_yard", "side_gate"}
    assert cams["frontdoor"].type == "doorbell" and cams["frontdoor"].blink_id.endswith("_doorbell_700001")
    assert cams["frontdoor"].name == "FrontDoor"  # the hub never renames on its own
    assert hub.camera_status["back_yard"] == {"online": True, "battery": "ok", "armed": True}  # the fake system is armed

    # Renamed in the Blink app: same camera, same folder, new Blink name.
    fake.homescreen["cameras"][0]["name"] = "Car Port"
    fake.homescreen["cameras"][1]["status"] = "offline"
    hub.blink._raw_home = None
    await hub.blink._read_status()
    cams = {c.id: c for c in hub.config.doc.system.cameras}
    assert "car_port" not in cams and cams["driveway"].blink_name == "Car Port"
    assert hub.camera_status["back_yard"]["online"] is False
    notes = [r["message"] for r in hub.db.all("SELECT message FROM events WHERE kind='system'")]
    assert any("renamed in Blink to Car Port" in n for n in notes)
    assert any("New doorbell" in n or "is a doorbell" in n for n in notes)


async def test_web_sign_in_with_pin_then_a_snapshot_becomes_the_latest_still(running_blink, fake):
    fake.verification = {"client": True}
    running_blink.trust_proxy()
    async with running_blink.web_client() as web:
        started = (await web.post("/api/v1/blink/login/start")).json()
        state = parse_qs(urlsplit(started["url"]).query)["state"][0]
        bad = await web.post("/api/v1/blink/login/complete", json={"callback_url": "https://example.com/"})
        assert bad.status_code == 400 and bad.json()["error"] == "bad_callback"
        done = await web.post("/api/v1/blink/login/complete", json={"callback_url": f"{REDIRECT}?code=c&state={state}"})
        assert done.status_code == 200 and done.json()["verification"] == "client"
        assert (await web.post("/api/v1/blink/pin/send")).status_code == 200
        wrong = await web.post("/api/v1/blink/pin", json={"pin": "000000"})
        assert wrong.status_code == 400 and wrong.json()["error"] == "bad_pin"
        ok = await web.post("/api/v1/blink/pin", json={"pin": "123456"})
        assert ok.json()["state"] == "ok"
        me = (await web.get("/api/v1/me")).json()
        assert me["blink"] == "ok" and me["caps"]["snapshot"] is True

        asked = await web.post("/api/v1/cameras/back_yard/still/refresh")
        assert asked.status_code == 202
        await wait_for(lambda: running_blink.hub.media.latest_still("back_yard") is not None, timeout=10)
        cams = {c["id"]: c for c in (await web.get("/api/v1/cameras")).json()["cameras"]}
        assert cams["back_yard"]["still_source"] == "snapshot"
        assert cams["back_yard"]["online"] is True
        again = await web.post("/api/v1/cameras/back_yard/still/refresh")
        assert again.json()["status"] == "cached"

        out = await web.post("/api/v1/blink/logout")
        assert out.json()["state"] == "needs_login"
        refused = await web.post("/api/v1/cameras/driveway/still/refresh")
        assert refused.status_code == 503 and refused.json()["blink"] == "needs_login"


async def test_viewers_cannot_sign_in(running_blink):
    running_blink.trust_proxy()
    async with running_blink.web_client(role="viewer") as web:
        assert (await web.post("/api/v1/blink/login/start")).status_code == 403
        assert (await web.post("/api/v1/blink/logout")).status_code == 403
        assert (await web.get("/api/v1/blink")).status_code == 200
