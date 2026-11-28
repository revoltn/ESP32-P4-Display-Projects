"""Offline fixtures. No test contacts Blink, GitHub or anything but 127.0.0.1.

The first fixture enforces that: any attempt to resolve or connect to a host
that is not the loopback interface fails the test, even if the code under test
swallows the error.
"""

from __future__ import annotations

import asyncio
import ipaddress
import shutil
import socket
import ssl
import subprocess
import sys
from pathlib import Path

import pytest
import trustme

sys.path.insert(0, str(Path(__file__).parent))

from fake_blink import FakeBlink  # noqa: E402
from fake_relay import FakeRelay  # noqa: E402

from h1_blink import redact  # noqa: E402
from h1_blink.reqlog import RequestLog, new_session  # noqa: E402
from h1_blink.tokenstore import TokenStore  # noqa: E402


class OutsideWorld(AssertionError):
    """Code under test tried to leave the machine."""


def _is_loopback(host) -> bool:
    if host in ("localhost", "", None):
        return True
    try:
        return ipaddress.ip_address(str(host).split("%", 1)[0]).is_loopback
    except ValueError:
        return False


@pytest.fixture(autouse=True)
def no_outside_network(monkeypatch):
    attempts: list[str] = []
    real_getaddrinfo = socket.getaddrinfo
    real_connect = socket.socket.connect

    def getaddrinfo(host, *args, **kwargs):
        if not _is_loopback(host):
            attempts.append(f"resolve {host}")
            raise OutsideWorld(f"test tried to resolve {host!r}")
        return real_getaddrinfo(host, *args, **kwargs)

    def connect(self, address):
        host = address[0] if isinstance(address, tuple) else address
        if isinstance(address, tuple) and not _is_loopback(host):
            attempts.append(f"connect {host}")
            raise OutsideWorld(f"test tried to connect to {host!r}")
        return real_connect(self, address)

    monkeypatch.setattr(socket, "getaddrinfo", getaddrinfo)
    monkeypatch.setattr(socket.socket, "connect", connect)

    loop_classes = [asyncio.selector_events.BaseSelectorEventLoop]
    if sys.platform == "win32":
        loop_classes.append(asyncio.proactor_events.BaseProactorEventLoop)
    for loop_class in loop_classes:
        real_sock_connect = loop_class.sock_connect

        def make(real):
            async def sock_connect(self, sock, address):
                host = address[0] if isinstance(address, tuple) else address
                if not _is_loopback(host):
                    attempts.append(f"connect {host}")
                    raise OutsideWorld(f"test tried to connect to {host!r}")
                return await real(self, sock, address)

            return sock_connect

        monkeypatch.setattr(loop_class, "sock_connect", make(real_sock_connect))

    yield attempts
    assert not attempts, f"network use outside 127.0.0.1: {attempts}"


@pytest.fixture(autouse=True)
def fresh_registry():
    """Each test starts with an empty list of known secrets."""
    redact.REGISTRY.reset()
    return redact.REGISTRY


@pytest.fixture
async def fake(tmp_path):
    server = FakeBlink()
    await server.start()
    yield server
    await server.stop()


@pytest.fixture
async def http(fake):
    """(session, request log) as the command line builds them."""
    log = RequestLog()
    session = new_session(log)
    yield session, log
    await session.close()


@pytest.fixture
def store(tmp_path):
    def make(name: str) -> TokenStore:
        return TokenStore(tmp_path / "state" / f"tokens.{name}.json")

    return make


@pytest.fixture(scope="session")
def certificate_authority():
    return trustme.CA()


@pytest.fixture
async def relay(certificate_authority):
    servers: list[FakeRelay] = []

    async def start(**options) -> FakeRelay:
        server = FakeRelay(certificate_authority, **options)
        await server.start()
        servers.append(server)
        return server

    yield start
    for server in servers:
        await server.stop()


@pytest.fixture(scope="session")
def ffmpeg_path():
    return shutil.which("ffmpeg")


@pytest.fixture(scope="session")
def real_transport_stream(ffmpeg_path):
    """Three seconds of H.264 + AAC in MPEG-TS, made locally. Skips without ffmpeg."""
    if not ffmpeg_path:
        pytest.skip("ffmpeg is not installed")
    done = subprocess.run(
        [
            ffmpeg_path, "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=15",
            "-f", "lavfi", "-i", "sine=frequency=880:sample_rate=16000",
            "-t", "3", "-c:v", "libx264", "-preset", "ultrafast", "-g", "15",
            "-c:a", "aac", "-ac", "1", "-f", "mpegts", "pipe:1",
        ],
        capture_output=True, check=False,
    )
    if done.returncode != 0 or len(done.stdout) < 188 * 10:
        pytest.skip("this ffmpeg build cannot make the test stream")
    return done.stdout


def synthetic_transport_stream(packets: int = 40) -> bytes:
    """Sync-correct but empty MPEG-TS packets; enough for framing tests."""
    return b"".join(
        bytes([0x47, 0x1F, 0xFF, 0x10]) + bytes([index % 256]) * 184 for index in range(packets)
    )


@pytest.fixture
def ts_bytes():
    return synthetic_transport_stream()


@pytest.fixture
def client_tls_context(certificate_authority):
    context = ssl.create_default_context()
    certificate_authority.configure_trust(context)
    return context
