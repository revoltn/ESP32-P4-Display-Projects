"""Who gets in: the proxy-header login on the web listener and device keys on the device listener."""

from __future__ import annotations

import json

import httpx
import pytest
import websockets
from websockets.asyncio.client import connect

from blink_hub import auth
from blink_hub.config_models import WebappCfg

from conftest import BREAK_GLASS, DEVICE_ID, DEVICE_KEY, PROXY, make_settings

ADMIN_HEADERS = {"Remote-User": "mallory", "Remote-Email": "mallory@example.org", "Remote-Role": "admin"}


# ---- web listener ------------------------------------------------------------------------------------


async def test_identity_headers_from_an_untrusted_peer_are_refused(running):
    running.trust_proxy(f"{PROXY}/32")
    async with running.web_client(peer="192.168.1.50", role="admin", user="mallory") as web:
        for path in ("/api/v1/me", "/api/v1/cameras", "/api/v1/config", "/api/v1/events", "/anything/else"):
            got = await web.get(path)
            assert got.status_code == 401 and got.json()["error"] == "untrusted_peer", path


async def test_nobody_is_trusted_until_a_proxy_is_configured(running):
    assert running.hub.config.doc.webapp.trusted_proxies == []
    async with running.web_client(peer=PROXY) as web:
        assert (await web.get("/api/v1/me")).status_code == 401
    async with running.web_client(peer="127.0.0.1") as web:
        assert (await web.get("/api/v1/me")).status_code == 401


async def test_the_peer_is_checked_before_any_identity_header_is_read(monkeypatch):
    """An untrusted peer is turned away without the header mapping being touched at all."""

    class Untouchable(dict):
        def get(self, key, default=None):  # pragma: no cover - reaching this is the failure
            raise AssertionError(f"header {key!r} was read before the peer was checked")

    with pytest.raises(auth.AuthError) as caught:
        auth.identify(peer="203.0.113.7", headers=Untouchable(), webapp=WebappCfg(trusted_proxies=["172.20.0.5/32"]))
    assert (caught.value.status, caught.value.code) == (401, "untrusted_peer")


async def test_trusted_peer_without_identity_is_401(running):
    running.trust_proxy()
    async with running.web_client(role=None, user=None) as web:
        got = await web.get("/api/v1/me")
        assert got.status_code == 401 and got.json()["error"] == "no_identity"
    async with running.web_client(role="admin", user=None) as web:  # a role without a person is no identity
        assert (await web.get("/api/v1/me")).status_code == 401


@pytest.mark.parametrize("role", [None, "", "guest", "administrator", "root"])
async def test_missing_or_unknown_role_is_denied(running, role):
    running.trust_proxy()
    async with running.web_client(role=role, user="kim") as web:
        got = await web.get("/api/v1/cameras")
        assert got.status_code == 403 and got.json()["error"] == "no_role"


async def test_roles_map_in_fixed_order_admin_first(running):
    running.trust_proxy()
    async with running.web_client(role="viewer") as web:
        me = (await web.get("/api/v1/me")).json()
        assert (me["user"], me["role"]) == ("kim", "viewer")
        assert (await web.get("/api/v1/cameras")).status_code == 200
        assert (await web.get("/api/v1/config")).status_code == 403
        assert (await web.post("/api/v1/devices", json={"id": "display-9"})).status_code == 403
    for offered in ("admin", "viewer, admin", "admin|viewer", "Viewer;ADMIN", "staff admin"):
        async with running.web_client(role=offered) as web:
            assert (await web.get("/api/v1/me")).json()["role"] == "admin", offered
    async with running.web_client(role=None, user=None, **{"Remote-Email": "kim@example.org", "Remote-Role": "viewer"}) as web:
        assert (await web.get("/api/v1/me")).json()["user"] == "kim@example.org"


async def test_role_names_and_per_user_roles_come_from_the_config(running):
    running.hub.config.patch(
        {"webapp": {"trusted_proxies": [f"{PROXY}/32"], "roles": {"admin": ["blink-admins"], "viewer": "guests"},
                    "users": {"sam@example.org": "viewer", "Kim": "admin"}}},
        if_match=None, actor="test",
    )
    async with running.web_client(role="blink-admins", user="pat") as web:
        assert (await web.get("/api/v1/me")).json()["role"] == "admin"
    async with running.web_client(role="guests", user="pat") as web:
        assert (await web.get("/api/v1/me")).json()["role"] == "viewer"
    async with running.web_client(role="admin", user="pat") as web:  # "admin" no longer means anything
        assert (await web.get("/api/v1/me")).status_code == 403
    async with running.web_client(role=None, user="kim") as web:  # per-user role, case-insensitive
        assert (await web.get("/api/v1/me")).json()["role"] == "admin"
    async with running.web_client(role=None, user=None, **{"Remote-Email": "sam@example.org"}) as web:
        assert (await web.get("/api/v1/me")).json()["role"] == "viewer"


async def test_default_role_can_be_viewer_but_never_admin(running):
    running.hub.config.patch({"webapp": {"trusted_proxies": [f"{PROXY}/32"], "default_role": "viewer"}}, if_match=None, actor="test")
    async with running.web_client(role=None, user="kim") as web:
        assert (await web.get("/api/v1/me")).json()["role"] == "viewer"
        assert (await web.get("/api/v1/config")).status_code == 403


async def test_underscore_spelled_identity_headers_are_ignored(running):
    """Only the hyphenated names count. ``Remote_User`` is a different header and carries nothing."""
    running.trust_proxy()
    async with running.web_client(role=None, user=None, Remote_User="mallory", Remote_Role="admin") as web:
        got = await web.get("/api/v1/me")
        assert got.status_code == 401 and got.json()["error"] == "no_identity"
    async with running.web_client(role=None, user="kim", Remote_Role="admin") as web:
        got = await web.get("/api/v1/me")
        assert got.status_code == 403 and got.json()["error"] == "no_role"
    async with running.web_client(role="viewer", user="kim", Remote_User="mallory", Remote_Role="admin", Remote_Email="m@x") as web:
        me = (await web.get("/api/v1/me")).json()
        assert (me["user"], me["role"], me["email"]) == ("kim", "viewer", None)


async def test_underscore_headers_through_the_real_listeners(running):
    """The same through uvicorn's own header parsing, on both listeners."""
    running.trust_proxy("127.0.0.1/32")
    async with httpx.AsyncClient(base_url=running.web_url) as web:
        got = await web.get("/api/v1/me", headers={"Remote_User": "mallory", "Remote_Role": "admin"})
        assert got.status_code == 401 and got.json()["error"] == "no_identity"
        got = await web.get("/api/v1/me", headers={"Remote-User": "kim", "Remote-Role": "viewer", "Remote_Role": "admin"})
        assert got.status_code == 200 and got.json()["role"] == "viewer"
    # On the device listener an underscore spelling is not a Remote-* header either: not refused, not read.
    async with running.device_client(Remote_User="admin") as dev:
        assert (await dev.get("/api/v1/cameras")).status_code == 200


@pytest.mark.parametrize("header", ["Remote-User", "Remote-Email", "Remote-Role", "Remote-Name"])
async def test_a_repeated_identity_header_is_refused(running, header):
    """A proxy that appends instead of replacing would otherwise let the client's own copy through."""
    running.trust_proxy()
    base = [("Remote-User", "kim"), ("Remote-Email", "kim@example.org"), ("Remote-Name", "Kim"), ("Remote-Role", "viewer")]
    async with running.web_client(role=None, user=None) as web:
        got = await web.get("/api/v1/me", headers=[*base, (header, "admin")])
        assert got.status_code == 401 and got.json()["error"] == "ambiguous_identity"
        assert (await web.get("/api/v1/me", headers=base)).status_code == 200


def test_ipv6_mapped_and_network_ranges_are_understood():
    nets = auth.parse_networks(["172.20.0.0/24", "fd00::/8"])
    assert auth.peer_trusted("172.20.0.5", nets)
    assert auth.peer_trusted("::ffff:172.20.0.5", nets)
    assert auth.peer_trusted("fd00::1", nets)
    assert not auth.peer_trusted("172.20.1.5", nets)
    assert not auth.peer_trusted("not-an-ip", nets) and not auth.peer_trusted(None, nets)


async def test_break_glass_is_off_unless_the_environment_enables_it(running):
    async with running.web_client(peer="192.168.1.50", role=None, user=None, Authorization=f"Bearer {BREAK_GLASS}") as web:
        assert (await web.get("/api/v1/me")).status_code == 401


async def test_break_glass_admin_when_enabled(tmp_path):
    from blink_hub.hub import Hub
    from blink_hub.api_web import create_web_app

    hub = Hub(make_settings(tmp_path, break_glass_token=BREAK_GLASS))
    await hub.start()
    try:
        def client(**headers):
            transport = httpx.ASGITransport(app=create_web_app(hub), client=("192.168.1.50", 5000))
            return httpx.AsyncClient(transport=transport, base_url="http://hub.test", headers=headers)

        async with client(Authorization=f"Bearer {BREAK_GLASS}") as web:
            me = (await web.get("/api/v1/me")).json()
            assert me["role"] == "admin" and me["break_glass"] is True
            assert (await web.get("/api/v1/config")).status_code == 200
        async with client(Authorization="Bearer wrong-token-wrong-token") as web:
            assert (await web.get("/api/v1/me")).status_code == 401
        async with client(**ADMIN_HEADERS) as web:  # forged identity headers still count for nothing
            assert (await web.get("/api/v1/me")).status_code == 401
    finally:
        await hub.stop()


def test_a_short_break_glass_token_is_refused_at_start(tmp_path):
    with pytest.raises(ValueError):
        make_settings(tmp_path, break_glass_token="short")


async def test_health_check_needs_no_login_and_says_nothing_else(running):
    async with running.web_client(peer="192.168.1.50", role=None, user=None) as web:
        got = await web.get("/healthz")
        assert got.status_code == 200 and set(got.json()) == {"ok", "version"}


async def test_web_listener_serves_no_device_routes(running):
    running.trust_proxy()
    async with running.web_client() as web:
        assert (await web.post("/api/v1/clips/query", json={"volume": "V", "clips": []})).status_code in (404, 405)
        assert (await web.post("/api/v1/device/register", json={})).status_code in (404, 405)


async def test_web_socket_follows_the_same_rules(running):
    url = f"ws://127.0.0.1:{running.servers.web_port}/api/v1/ws"
    with pytest.raises(websockets.exceptions.InvalidStatus) as caught:  # 127.0.0.1 is not a trusted proxy yet
        async with connect(url, additional_headers=ADMIN_HEADERS, proxy=None):
            pass
    assert caught.value.response.status_code == 403

    running.trust_proxy("127.0.0.1/32")
    with pytest.raises(websockets.exceptions.InvalidStatus):  # trusted peer, but no identity
        async with connect(url, proxy=None):
            pass
    async with connect(url, additional_headers={"Remote-User": "kim", "Remote-Role": "viewer"}, proxy=None) as ws:
        hello = json.loads(await ws.recv())
        assert hello["t"] == "hello" and hello["blink"] == "not_configured"


# ---- device listener ---------------------------------------------------------------------------------


async def test_wrong_or_missing_device_key_is_refused(running):
    async with httpx.AsyncClient(base_url=running.device_url) as anon:
        for headers in (
            {},
            {"X-Device-Id": DEVICE_ID},
            {"X-Api-Key": DEVICE_KEY},
            {"X-Device-Id": DEVICE_ID, "X-Api-Key": "wrong"},
            {"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY.upper()},
            {"X-Device-Id": "display-2", "X-Api-Key": DEVICE_KEY},  # the key belongs to another display
        ):
            got = await anon.get("/api/v1/cameras", headers=headers)
            assert got.status_code == 401 and got.json()["error"] == "bad_device_key", headers
        ok = await anon.get("/api/v1/cameras", headers={"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY})
        assert ok.status_code == 200


@pytest.mark.parametrize("header", ["Remote-User", "Remote-Role", "Remote-Email", "Remote-Name", "remote-anything"])
async def test_remote_headers_on_the_device_listener_are_refused(running, header):
    async with running.device_client(**{header: "admin"}) as dev:  # even with the right key
        got = await dev.get("/api/v1/cameras")
        assert got.status_code == 403 and got.json()["error"] == "identity_headers_refused"
        put = await dev.put("/api/v1/clips/blink/26-04/26-04-28/04-38-40_garage_001.mp4", content=b"x",
                            headers={"Upload-Length": "1", "X-Clip-Crc32": "00000000", "X-Volume": "V"})
        assert put.status_code == 403


async def test_device_listener_serves_no_web_routes(running):
    async with running.device_client(**ADMIN_HEADERS) as dev:
        assert (await dev.get("/api/v1/me")).status_code == 404
    async with running.device_client() as dev:
        for path in ("/api/v1/me", "/api/v1/config", "/api/v1/events", "/api/v1/system", "/api/v1/devices"):
            assert (await dev.get(path)).status_code == 404, path


async def test_device_socket_needs_the_key_and_refuses_remote_headers(running):
    url = f"ws://127.0.0.1:{running.servers.device_port}/api/v1/device/ws"
    good = {"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}
    for headers in ({}, {"X-Device-Id": DEVICE_ID, "X-Api-Key": "wrong"}, {**good, "Remote-User": "admin"}):
        with pytest.raises(websockets.exceptions.InvalidStatus) as caught:
            async with connect(url, additional_headers=headers, proxy=None):
                pass
        assert caught.value.response.status_code == 403
    async with connect(url, additional_headers=good, proxy=None) as ws:
        assert json.loads(await ws.recv())["t"] == "hello"


async def test_keys_are_per_device_and_can_be_rotated(running):
    running.trust_proxy()
    async with running.web_client(role="admin") as web:
        made = await web.post("/api/v1/devices", json={"id": "display-2", "name": "Kitchen"})
        assert made.status_code == 201
        key2 = made.json()["key"]
        assert (await web.post("/api/v1/devices", json={"id": "display-2"})).status_code == 409
        assert "display-2" in running.hub.config.doc.esp_devices

        async with httpx.AsyncClient(base_url=running.device_url) as dev:
            two = {"X-Device-Id": "display-2", "X-Api-Key": key2}
            assert (await dev.get("/api/v1/cameras", headers=two)).status_code == 200
            assert (await dev.get("/api/v1/cameras", headers={"X-Device-Id": DEVICE_ID, "X-Api-Key": key2})).status_code == 401

            rotated = (await web.post("/api/v1/devices/display-2/key")).json()["key"]
            assert rotated != key2
            assert (await dev.get("/api/v1/cameras", headers=two)).status_code == 401
            assert (await dev.get("/api/v1/cameras", headers={**two, "X-Api-Key": rotated})).status_code == 200

            assert (await web.delete("/api/v1/devices/display-2")).status_code == 204
            assert (await dev.get("/api/v1/cameras", headers={**two, "X-Api-Key": rotated})).status_code == 401

    # Keys are in the private folder, never on the share.
    share_text = "".join(p.read_text(encoding="utf-8", errors="ignore") for p in running.share.rglob("*.json"))
    assert DEVICE_KEY not in share_text and rotated not in share_text
    assert DEVICE_KEY in running.hub.settings.secrets_path.read_text(encoding="utf-8")
