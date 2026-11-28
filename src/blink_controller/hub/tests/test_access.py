"""Roles, the Origin rule, security headers and the audit log on the web listener (kents_plan_v02 2.1, 2.2).

The role matrix is table-driven over EVERY route the web app has: a new route fails here until it is
given a minimum role (access.Require) and that role is written into EXPECTED_ROLES below.
"""

from __future__ import annotations

import json
import logging
import re
import time

import httpx
import pytest
import websockets
from fastapi import FastAPI
from websockets.asyncio.client import connect

from blink_hub import audit as audit_store
from blink_hub import websec
from blink_hub.access import Require, check_routes, guarded_routes, requirements
from blink_hub.api_web import OPEN_PATHS, create_web_app
from blink_hub.auth import ROLES, role_at_least
from blink_hub.config import ConfigInvalid
from blink_hub.hub import Hub

from conftest import BREAK_GLASS, PROXY, make_settings

# The lowest role of every web route (kents_plan_v02 2.2). Changing one is a decision: change it here too.
EXPECTED_ROLES = {
    "GET /api/v1/me": "viewer",
    "GET /api/v1/cameras": "viewer",
    "GET /api/v1/cameras/{camera_id}/still": "viewer",
    "POST /api/v1/cameras/{camera_id}/still/refresh": "family",
    "GET /api/v1/events": "viewer",
    "GET /api/v1/timeline": "viewer",
    "GET /api/v1/export/plan": "family",
    "GET /api/v1/export.zip": "family",
    "POST /api/v1/export/log": "family",
    "POST /api/v1/events/mark-all-reviewed": "viewer",
    "GET /api/v1/events/{event_id}": "viewer",
    "PATCH /api/v1/events/{event_id}": "viewer",  # pinning inside it: family (access.demand)
    "DELETE /api/v1/events/{event_id}": "admin",
    "GET /api/v1/events/{event_id}/clip": "viewer",
    "GET /api/v1/events/{event_id}/thumb": "viewer",
    "GET /api/v1/stills/{still_id}": "viewer",
    "GET /api/v1/system": "viewer",  # storage paths and display addresses inside it: family (left out for a viewer)
    "GET /api/v1/health": "viewer",
    "POST /api/v1/retention/sweep": "admin",
    "GET /api/v1/audit": "admin",
    "GET /api/v1/alerts": "viewer",
    "GET /api/v1/alerts/state": "viewer",
    "POST /api/v1/alerts/snooze": "family",
    "DELETE /api/v1/alerts/snooze/{scope}": "family",
    "POST /api/v1/alerts/targets/{name}/test": "admin",
    "GET /api/v1/devices": "viewer",
    "POST /api/v1/devices": "admin",
    "POST /api/v1/devices/{device_id}/key": "admin",
    "DELETE /api/v1/devices/{device_id}": "admin",
    "POST /api/v1/devices/{device_id}/cmd": "admin",
    "GET /api/v1/devices/{device_id}/log": "family",
    "GET /api/v1/devices/{device_id}/metrics": "viewer",
    "GET /api/v1/config": "admin",
    "PATCH /api/v1/config": "admin",
    "GET /api/v1/config/schema": "viewer",
    "GET /api/v1/config/history": "admin",
    "GET /api/v1/config/history/{version}": "admin",
    "POST /api/v1/config/rollback/{version}": "admin",
    "GET /api/v1/secrets": "admin",
    "PUT /api/v1/secrets/{name}": "admin",
    "DELETE /api/v1/secrets/{name}": "admin",
    "GET /api/v1/blink": "viewer",
    "POST /api/v1/blink/login/start": "admin",
    "POST /api/v1/blink/login/complete": "admin",
    "POST /api/v1/blink/pin/send": "admin",
    "POST /api/v1/blink/pin": "admin",
    "POST /api/v1/blink/logout": "admin",
    "POST /api/v1/blink/refresh": "admin",
    "POST /api/v1/live": "viewer",
    "GET /api/v1/live/{sid}": "viewer",
    "DELETE /api/v1/live/{sid}": "viewer",
    "WS /api/v1/live/{sid}/ts": "viewer",
    "WS /api/v1/live/{sid}/talk": "family",
    "WS /api/v1/ws": "viewer",
    # Phone notifications (api_push.py): any role; a device or a preference is the caller's own (admin: any device).
    "GET /api/v1/push/key": "viewer",
    "POST /api/v1/push/subs": "viewer",
    "GET /api/v1/push/subs": "viewer",
    "PATCH /api/v1/push/subs/{sub_id}": "viewer",
    "DELETE /api/v1/push/subs/{sub_id}": "viewer",
    "POST /api/v1/push/test": "viewer",
    "GET /api/v1/push/log": "viewer",
    "GET /api/v1/me/prefs": "viewer",
    "PUT /api/v1/me/prefs": "viewer",
}
# Routes with no role at all, on purpose: the health probe, and a notification's picture (a signed link is its gate).
EXPECTED_OPEN = {"/healthz", "/api/v1/push/pic/{event_id}"}
ROLE_CODES = {"viewer_required", "family_required", "admin_required", "export_not_allowed"}


def concrete(path: str) -> str:
    """A route's path with every parameter filled in (999, a version that does not exist, for a number; x otherwise)."""
    return re.sub(r"\{(\w+)\}", lambda m: "999" if m.group(1) == "version" else "x", path)


def http_routes(app) -> list[tuple[str, str, object]]:
    out = []
    for route in guarded_routes(app):
        for method in sorted(getattr(route, "methods", None) or ()):
            if route.path not in OPEN_PATHS:
                out.append((method, route.path, route))
    return out


@pytest.fixture
async def web(running):
    running.trust_proxy()
    return running


# ---- every route declares a role ---------------------------------------------------------------------


def test_every_route_declares_exactly_the_expected_minimum_role(tmp_path):
    app = create_web_app(Hub(make_settings(tmp_path)))
    table = check_routes(app, OPEN_PATHS)  # raises when a route has none
    assert table == EXPECTED_ROLES
    assert set(OPEN_PATHS) == EXPECTED_OPEN
    for route in guarded_routes(app):
        if route.path in OPEN_PATHS:
            assert requirements(route) == [] and getattr(route, "methods", None) == {"GET"}, route.path
    for route in guarded_routes(app):
        if route.path not in OPEN_PATHS:
            assert len(requirements(route)) == 1, route.path


def test_a_route_without_a_role_stops_the_app_from_being_built():
    app = FastAPI()

    @app.get("/api/v1/forgotten")
    async def forgotten() -> dict:
        return {}

    with pytest.raises(RuntimeError, match="forgotten"):
        check_routes(app, ())
    with pytest.raises(ValueError):
        Require("guest")


def test_the_role_order():
    assert ROLES == ("viewer", "family", "admin")
    assert role_at_least("admin", "family") and role_at_least("family", "family") and not role_at_least("viewer", "family")
    assert not role_at_least(None, "viewer") and not role_at_least("root", "viewer")


async def test_role_matrix_over_every_route_and_role(web):
    app = create_web_app(web.hub)
    for role in ROLES:
        async with web.web_client(role=role, user=f"u-{role}") as client:
            for method, path, _ in http_routes(app):
                minimum = EXPECTED_ROLES[f"{method} {path}"]
                body = {} if method in ("POST", "PUT", "PATCH") else None
                got = await client.request(method, concrete(path), json=body)
                error = got.json().get("error") if got.headers.get("content-type", "").startswith("application/json") else None
                if role_at_least(role, minimum):
                    assert not (got.status_code == 403 and error in ROLE_CODES), (role, method, path, got.status_code, error)
                else:
                    assert got.status_code == 403 and error in ROLE_CODES, (role, method, path, got.status_code, error)


async def test_family_may_pin_snooze_and_export_but_not_delete_or_configure(web):
    event_id = web.hub.events.record_system("test", "an event to pin")
    async with web.web_client(role="viewer", user="vic") as viewer:
        got = await viewer.patch(f"/api/v1/events/{event_id}", json={"pinned": True})
        assert (got.status_code, got.json()["error"]) == (403, "family_required")
        assert (await viewer.patch(f"/api/v1/events/{event_id}", json={"reviewed": True})).status_code == 200
        assert (await viewer.post("/api/v1/cameras/front/still/refresh")).json()["error"] == "family_required"
        assert (await viewer.get("/api/v1/export/plan", params={"from": "0", "to": "60"})).json()["error"] == "export_not_allowed"
    async with web.web_client(role="family", user="fay") as family:
        me = (await family.get("/api/v1/me")).json()
        assert me["role"] == "family"
        assert (await family.patch(f"/api/v1/events/{event_id}", json={"pinned": True})).json()["pinned"] is True
        assert (await family.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 5})).status_code == 200
        assert (await family.get("/api/v1/export/plan", params={"from": "0", "to": "60"})).status_code == 200
        assert (await family.delete(f"/api/v1/events/{event_id}")).json()["error"] == "admin_required"
        assert (await family.get("/api/v1/config")).json()["error"] == "admin_required"
        assert (await family.get("/api/v1/audit")).json()["error"] == "admin_required"


async def test_a_viewer_gets_no_paths_addresses_or_display_journal(web):
    web.hub.config.patch({"system": {"share_network_path": "\\\\nas\\share\\Blink"}}, if_match=None, actor="test")
    web.hub.devices.create("hall", "Hall")
    web.hub.devices.register("hall", {"firmware": "1.0"}, "192.0.2.10")
    for role in ROLES:
        async with web.web_client(role=role, user=f"u-{role}") as c:
            system = (await c.get("/api/v1/system")).json()
            devices = (await c.get("/api/v1/devices")).json()["devices"]
            log = await c.get("/api/v1/devices/hall/log")
            (in_system,) = [d for d in system["devices"] if d["id"] == "hall"]
            (listed,) = [d for d in devices if d["id"] == "hall"]
            if role == "viewer":
                assert "storage" not in system and system["share"]["network_path"] is None
                assert in_system["ip"] is None and listed["ip"] is None
                assert (log.status_code, log.json()["error"]) == (403, "family_required")
                # the rest of the page is still there
                assert system["share"]["total_bytes"] is not None and system["hub"]["version"]
                assert in_system["firmware"] == "1.0"
            else:
                assert system["storage"]["share"]["path"] and system["share"]["network_path"] == "\\\\nas\\share\\Blink"
                assert in_system["ip"] == "192.0.2.10" and listed["ip"] == "192.0.2.10"
                assert log.status_code == 200 and log.json()["device"] == "hall"


async def test_the_picture_link_is_the_only_way_in_without_an_identity(web):
    event_id = web.hub.events.record_system("test", "x")
    before = web.hub.db.scalar("SELECT COUNT(*) FROM audit")
    async with web.web_client(role=None, user=None) as anon:
        # A GET of exactly /push/pic/<event> reaches the route, whose signature check answers.
        reached = await anon.get(f"/api/v1/push/pic/{event_id}", params={"e": "1", "s": "x"})
        assert reached.json()["error"] in ("bad_link", "link_expired")
        # Anything else needs an identity: another method, a deeper path, a neighbour route.
        assert (await anon.post(f"/api/v1/push/pic/{event_id}", params={"e": "1", "s": "x"})).status_code == 401
        assert (await anon.get(f"/api/v1/push/pic/{event_id}/more", params={"e": "1", "s": "x"})).status_code == 401
        assert (await anon.get("/api/v1/push/pic/", params={"e": "1", "s": "x"})).status_code == 401
        assert (await anon.get("/api/v1/push/subs")).status_code == 401
    assert web.hub.db.scalar("SELECT COUNT(*) FROM audit") == before  # no identity, nothing changed: no audit row


@pytest.mark.parametrize("headers", [
    {"Origin": "http://hub.test", "Sec-Fetch-Site": "same-origin", "Sec-Fetch-Mode": "cors"},  # the worker's snooze, no Referer
    {"Origin": "http://hub.test", "Sec-Fetch-Site": "same-origin", "Sec-Fetch-Mode": "cors", "Referer": "http://hub.test/sw.js"},
    {"Origin": "http://hub.test", "Sec-Fetch-Site": "same-origin", "Sec-Fetch-Mode": "cors", "Referer": "http://hub.test/events"},  # outbox replay
])
async def test_the_service_worker_and_the_outbox_pass_the_origin_rule(web, headers):
    async with web.web_client(role="family", user="fay") as c:
        got = await c.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 60}, headers=headers)
        assert got.status_code == 200, got.text
        event_id = web.hub.events.record_system("test", "x")
        assert (await c.patch(f"/api/v1/events/{event_id}", json={"reviewed": True}, headers=headers)).status_code == 200


# ---- configuration: family names, users and people ----------------------------------------------------


async def test_family_comes_from_the_role_header_the_users_map_and_people(web):
    web.hub.config.patch({"webapp": {"roles": {"family": ["household"]}, "users": {"sam": "family"}},
                          "system": {"people": [{"id": "p1", "name": "Parent One", "logins": ["pat", "pat@example.org"], "role": "family"},
                                                {"id": "p2", "name": "Admin Two", "logins": ["ann"], "role": "admin"}]}},
                         if_match=None, actor="test")
    async with web.web_client(role="household", user="zed") as c:
        assert (await c.get("/api/v1/me")).json()["role"] == "family"
    async with web.web_client(role=None, user="SAM") as c:
        assert (await c.get("/api/v1/me")).json()["role"] == "family"
    async with web.web_client(role=None, user=None, **{"Remote-Email": "Pat@Example.org", "Remote-Name": "pat from proxy"}) as c:
        me = (await c.get("/api/v1/me")).json()
        assert (me["role"], me["person"], me["name"], me["user"]) == ("family", "p1", "Parent One", "Pat@Example.org")
    async with web.web_client(role="viewer", user="pat") as c:  # the higher of header and person wins
        assert (await c.get("/api/v1/me")).json()["role"] == "family"
    async with web.web_client(role="viewer", user="ann") as c:
        assert (await c.get("/api/v1/me")).json()["role"] == "admin"
    async with web.web_client(role=None, user="nobody") as c:
        assert (await c.get("/api/v1/me")).json()["error"] == "no_role"


@pytest.mark.parametrize("people, why", [
    ([{"id": "a", "name": "A", "logins": ["x"]}, {"id": "a", "name": "B", "logins": ["y"]}], "duplicate person id"),
    ([{"id": "a", "name": "A", "logins": ["Same"]}, {"id": "b", "name": "B", "logins": ["same"]}], "given to both"),
    ([{"id": "a", "name": "A", "logins": []}], "at least 1"),
    ([{"id": "a", "name": "  ", "logins": ["x"]}], "visible"),
    ([{"id": "a", "name": "A", "logins": ["two words"]}], "spaces"),
    ([{"id": "a", "name": "A", "logins": ["x"], "role": "owner"}], "Input should be"),
    ([{"id": "Bad Id", "name": "A", "logins": ["x"]}], "pattern"),
])
async def test_people_are_validated(web, people, why):
    with pytest.raises(ConfigInvalid) as caught:
        web.hub.config.patch({"system": {"people": people}}, if_match=None, actor="test")
    assert why in str(caught.value) + json.dumps(caught.value.errors)


async def test_display_names_replace_sign_in_names_where_the_app_says_who(web):
    web.hub.config.patch({"system": {"people": [{"id": "p1", "name": "Parent One", "logins": ["pat"], "role": "family"}]}},
                         if_match=None, actor="test")
    event_id = web.hub.events.record_system("test", "x")
    async with web.web_client(role=None, user="pat") as c:
        got = (await c.patch(f"/api/v1/events/{event_id}", json={"reviewed": True})).json()
        assert got["reviewed_by"] == ["pat"] and got["reviewed_by_names"] == ["Parent One"]
        snoozes = (await c.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 5})).json()["snoozes"]
        assert (snoozes[0]["by"], snoozes[0]["by_name"]) == ("pat", "Parent One")
    async with web.web_client(role="admin", user="root") as admin:
        rows = (await admin.get("/api/v1/audit", params={"user": "pat"})).json()["rows"]
        assert rows and all(r["name"] == "Parent One" for r in rows)


async def test_allowed_origins_must_be_origins(web):
    with pytest.raises(ConfigInvalid):
        web.hub.config.patch({"webapp": {"allowed_origins": ["https://example.org/path"]}}, if_match=None, actor="test")
    web.hub.config.patch({"webapp": {"allowed_origins": ["HTTP://Dev.Example.org:5173"]}}, if_match=None, actor="test")
    assert web.hub.config.doc.webapp.allowed_origins == ["http://dev.example.org:5173"]


# ---- the Origin rule (CSRF) ---------------------------------------------------------------------------


@pytest.mark.parametrize("headers, ok", [
    ({}, True),  # a program: no Origin, no Referer, no Sec-Fetch-*
    ({"Origin": "http://hub.test"}, True),  # the address the browser used (Host)
    ({"Origin": "https://app.example.org"}, True),  # webapp.public_url
    ({"Origin": "http://localhost:5173"}, True),  # webapp.allowed_origins
    ({"Referer": "http://hub.test/events/1"}, True),
    ({"Origin": "https://evil.example.net"}, False),
    ({"Origin": "null"}, False),
    ({"Origin": "http://hub.test:8080"}, False),  # another port is another origin
    ({"Origin": "https://app.example.org.evil.example.net"}, False),
    ({"Referer": "https://evil.example.net/page"}, False),
    ({"Sec-Fetch-Site": "cross-site"}, False),  # a browser that sent no Origin
    ({"Origin": "https://evil.example.net", "Referer": "http://hub.test/"}, False),  # Origin wins
])
async def test_state_changing_requests_need_this_apps_origin(web, headers, ok):
    web.hub.config.patch({"webapp": {"public_url": "https://app.example.org", "allowed_origins": ["http://localhost:5173"]}},
                         if_match=None, actor="test")
    async with web.web_client(role="family", user="fay") as c:
        got = await c.post("/api/v1/alerts/snooze", json={"scope": "all", "minutes": 5}, headers=headers)
        if ok:
            assert got.status_code == 200, got.text
        else:
            assert (got.status_code, got.json()["error"]) == (403, "bad_origin")
        # Reading is never refused for its origin (nothing changes, and the answer is not readable cross-site).
        assert (await c.get("/api/v1/me", headers=headers)).status_code == 200


async def test_a_refused_origin_is_logged_once(web, caplog):
    async with web.web_client(role="admin") as c:
        with caplog.at_level(logging.WARNING, logger="blink_hub.api_web"):
            for _ in range(3):
                got = await c.delete("/api/v1/secrets/x", headers={"Origin": "https://evil.example.net"})
                assert got.status_code == 403
    assert sum("https://evil.example.net" in r.getMessage() for r in caplog.records) == 1


async def test_websocket_upgrades_need_this_apps_origin(running):
    running.trust_proxy("127.0.0.1/32")
    url = f"ws://127.0.0.1:{running.servers.web_port}/api/v1/ws"
    who = {"Remote-User": "kim", "Remote-Role": "viewer"}
    with pytest.raises(websockets.exceptions.InvalidStatus) as caught:
        async with connect(url, additional_headers=who, origin="https://evil.example.net", proxy=None):
            pass
    assert caught.value.response.status_code == 403
    async with connect(url, additional_headers=who, origin=f"http://127.0.0.1:{running.servers.web_port}", proxy=None) as ws:
        assert json.loads(await ws.recv())["t"] == "hello"


async def test_the_device_listener_has_no_origin_rule_and_no_identity(running):
    async with running.device_client(Origin="https://evil.example.net") as dev:
        assert (await dev.get("/api/v1/cameras")).status_code == 200
    async with running.device_client(**{"Remote-User": "admin", "Origin": "http://hub.test"}) as dev:
        assert (await dev.get("/api/v1/cameras")).json()["error"] == "identity_headers_refused"


def test_origin_helper_edge_cases():
    check = websec.check_origin
    assert check("GET", {"origin": "https://evil.example.net"}, public_url="", allowed=()) == (True, None)
    assert check("POST", {"origin": "HTTPS://HUB.example.org:443", "host": "hub.example.org"}, public_url="", allowed=())[0]
    assert check("POST", {"origin": "http://[::1]:8781", "host": "[::1]:8781"}, public_url="", allowed=())[0]
    assert not check("POST", {"origin": "javascript:alert(1)", "host": "x"}, public_url="", allowed=())[0]
    assert not check("POST", {"origin": "http://hub.test", "host": "hub.test; evil"}, public_url="", allowed=())[0]
    assert not check("GET", {"sec-fetch-mode": "websocket"}, public_url="", allowed=(), websocket=True)[0]
    assert check("GET", {}, public_url="", allowed=(), websocket=True)[0]


# ---- security headers ---------------------------------------------------------------------------------

CSP = ("default-src 'self'; script-src 'self' blob:; style-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:; "
       "font-src 'self'; worker-src 'self'; manifest-src 'self'; frame-src 'none'; frame-ancestors 'none'; base-uri 'self'; "
       "form-action 'self'; object-src 'none'; connect-src 'self' ws://hub.test wss://hub.test")


def assert_secure(res: httpx.Response, cache: str | None = None) -> None:
    h = res.headers
    assert h["content-security-policy"] == CSP, h.get("content-security-policy")
    assert h["x-content-type-options"] == "nosniff" and h["x-frame-options"] == "DENY"
    assert h["referrer-policy"] == "same-origin"
    assert h["cross-origin-opener-policy"] == "same-origin" and h["cross-origin-resource-policy"] == "same-origin"
    policy = h["permissions-policy"]
    assert "microphone=(self)" in policy and "camera=()" in policy and "geolocation=()" in policy
    assert "public" not in h.get("cache-control", "")
    if cache is not None:
        assert h["cache-control"] == cache, (res.request.url, h.get("cache-control"))


async def test_headers_on_every_kind_of_answer(tmp_path):
    dist = tmp_path / "dist"
    (dist / "assets").mkdir(parents=True)
    (dist / "index.html").write_text("<!doctype html><title>t</title>", encoding="utf-8")
    (dist / "assets" / "app-abc123.js").write_text("console.log(1)", encoding="utf-8")
    (dist / "favicon.svg").write_text("<svg xmlns='http://www.w3.org/2000/svg'/>", encoding="utf-8")
    (dist / "sw.js").write_text("self.addEventListener('push', () => {});", encoding="utf-8")
    (dist / "manifest.webmanifest").write_text('{"name": "t"}', encoding="utf-8")
    hub = Hub(make_settings(tmp_path, web_dist=str(dist)))
    await hub.start()
    try:
        hub.config.patch({"webapp": {"trusted_proxies": [f"{PROXY}/32"]}}, if_match=None, actor="test")
        event_id = hub.events.record_system("test", "x")
        transport = httpx.ASGITransport(app=create_web_app(hub), client=(PROXY, 4000))
        async with httpx.AsyncClient(transport=transport, base_url="http://hub.test", headers={"Remote-User": "kim", "Remote-Role": "viewer"}) as c:
            assert_secure(await c.get("/api/v1/me"), "no-store")  # JSON
            assert_secure(await c.get("/"), "no-cache")  # the page
            assert_secure(await c.get("/timeline"), "no-cache")  # a page route, served index.html
            assert_secure(await c.get("/assets/app-abc123.js"), "private, max-age=31536000, immutable")
            assert_secure(await c.get("/favicon.svg"), "no-cache")
            # The installable app's worker and manifest: the policy too, and never cached (the browser checks the
            # worker for an update on every navigation), whatever the cache rule for hashed assets says.
            worker = await c.get("/sw.js")
            assert_secure(worker, "no-cache")
            assert worker.headers["content-type"].startswith("text/javascript") and worker.headers["service-worker-allowed"] == "/"
            manifest = await c.get("/manifest.webmanifest")
            assert_secure(manifest, "no-cache")
            assert manifest.headers["content-type"].startswith("application/manifest+json")
            assert "worker-src 'self'" in worker.headers["content-security-policy"] and "manifest-src 'self'" in CSP
            assert_secure(await c.get(f"/api/v1/events/{event_id}/thumb"), "no-store")  # media route, 404 here
            assert_secure(await c.get("/api/v1/stills/nothing"), "no-store")
            assert_secure(await c.get("/api/v1/config"), "no-store")  # a refusal
            assert_secure(await c.post("/api/v1/live", json={"camera": "x"}, headers={"Origin": "https://evil.example.net"}))
            assert_secure(await c.get("/healthz"), "no-cache")
        transport = httpx.ASGITransport(app=create_web_app(hub), client=("203.0.113.9", 4000))
        async with httpx.AsyncClient(transport=transport, base_url="http://hub.test") as anon:
            assert_secure(await anon.get("/api/v1/me"), "no-store")  # 401 untrusted_peer
    finally:
        await hub.stop()


# ---- break-glass and the proxy's address ----------------------------------------------------------------


async def test_break_glass_is_never_reachable_through_the_proxy_and_always_audited(tmp_path):
    hub = Hub(make_settings(tmp_path, break_glass_token=BREAK_GLASS))
    await hub.start()
    try:
        hub.config.patch({"webapp": {"trusted_proxies": [f"{PROXY}/32"]}}, if_match=None, actor="test")

        def client(peer: str, **headers: str) -> httpx.AsyncClient:
            transport = httpx.ASGITransport(app=create_web_app(hub), client=(peer, 5000))
            return httpx.AsyncClient(transport=transport, base_url="http://hub.test", headers=headers)

        bearer = {"Authorization": f"Bearer {BREAK_GLASS}"}
        async with client(PROXY, **bearer) as through_proxy:  # the token through the proxy counts for nothing
            assert (await through_proxy.get("/api/v1/me")).json()["error"] == "no_identity"
        async with client(PROXY, **bearer, **{"Remote-User": "kim", "Remote-Role": "viewer"}) as stepping_up:
            me = (await stepping_up.get("/api/v1/me")).json()
            assert (me["role"], me["break_glass"]) == ("viewer", False)
        async with client("192.168.1.50", **bearer, **{"Remote-User": "kim"}) as mixed:
            assert (await mixed.get("/api/v1/me")).json()["error"] == "break_glass_refused"
        async with client("192.168.1.50", **bearer) as local:
            me = (await local.get("/api/v1/me")).json()
            assert (me["role"], me["break_glass"], me["user"]) == ("admin", True, "break-glass")
            assert (await local.delete("/api/v1/secrets/none")).status_code == 404
        rows = hub.audit.list(user="break-glass")
        actions = [r["action"] for r in reversed(rows)]
        assert actions == ["sign_in", "me", "secret_delete"]  # every request, reads included
        assert all(r["detail"].get("via") == "break_glass" for r in rows if r["action"] != "sign_in")
        assert rows[0]["detail"]["status"] == 404 and rows[0]["target"] == "none"
    finally:
        await hub.stop()


async def test_forwarded_headers_never_make_a_client_the_proxy(running):
    running.trust_proxy(f"{PROXY}/32")  # the real peer below is 127.0.0.1
    spoofs = ({"X-Forwarded-For": PROXY}, {"X-Real-IP": PROXY}, {"Forwarded": f"for={PROXY};proto=https"},
              {"X-Forwarded-Host": "hub.test", "X-Forwarded-For": f"{PROXY}, {PROXY}"}, {"X-Client-IP": PROXY})
    async with httpx.AsyncClient(base_url=running.web_url) as c:
        for spoof in spoofs:
            got = await c.get("/api/v1/me", headers={**spoof, "Remote-User": "mallory", "Remote-Role": "admin"})
            assert (got.status_code, got.json()["error"]) == (401, "untrusted_peer"), spoof


# ---- the audit log ------------------------------------------------------------------------------------


async def test_every_state_changing_route_leaves_an_audit_row(web):
    app = create_web_app(web.hub)
    async with web.web_client(role="admin", user="ann") as admin, web.web_client(role="viewer", user="vic") as viewer:
        for method, path, route in http_routes(app):
            if method not in ("POST", "PUT", "PATCH", "DELETE"):
                continue
            need = requirements(route)[0]
            action = need.action or route.name
            for client, who in ((admin, "ann"), (viewer, "vic")):
                before = web.hub.db.scalar("SELECT COALESCE(MAX(id), 0) FROM audit")
                body = {} if method in ("POST", "PUT", "PATCH") else None
                got = await client.request(method, concrete(path), json=body)
                rows = web.hub.db.all("SELECT * FROM audit WHERE id > ? AND action NOT IN ('sign_in', 'role_changed')", (before,))
                assert len(rows) == 1, (who, method, path, [r["action"] for r in rows])
                row = rows[0]
                detail = json.loads(row["detail_json"])
                assert (row["user"], row["action"], detail["status"], detail["method"]) == (who, action, got.status_code, method), path
                if who == "vic" and not role_at_least("viewer", need.minimum):
                    assert detail["refused"] in ROLE_CODES


async def test_secret_values_never_reach_the_audit_log(web):
    async with web.web_client(role="admin", user="ann") as admin:
        assert (await admin.put("/api/v1/secrets/apprise_x", json={"value": "tgram://very-secret-token-123/456"})).status_code == 204
        etag = (await admin.get("/api/v1/config")).headers["etag"]
        got = await admin.patch("/api/v1/config", json={"system": {"people": [{"id": "p", "name": "P", "logins": ["p"]}]},
                                                         "webapp": {"default_role": "none"}}, headers={"If-Match": etag})
        assert got.status_code == 200
    text = json.dumps([dict(r) for r in web.hub.db.all("SELECT * FROM audit")])
    assert "very-secret-token" not in text
    (row,) = web.hub.audit.list(action="secret_put")
    assert row["target"] == "apprise_x"
    (row,) = web.hub.audit.list(action="config_patch")
    assert row["detail"]["sections"] == ["system.people", "webapp.default_role"] and row["detail"]["status"] == 200


async def test_sign_ins_once_a_day_and_role_changes(web):
    log = web.hub.audit
    t0 = time.time()
    assert log.seen(user="kim", role="viewer", ip="198.51.100.7", now=t0) == "sign_in"
    assert log.seen(user="kim", role="viewer", ip="198.51.100.7", now=t0 + 60) is None
    assert log.seen(user="kim", role="family", ip="198.51.100.7", now=t0 + 120) == "role_changed"
    assert log.seen(user="kim", role="family", ip=None, now=t0 + 2 * 86400) == "sign_in"
    log._seen.clear()  # a restart: the last row in the table decides
    assert log.seen(user="kim", role="family", ip=None, now=t0 + 2 * 86400 + 5) is None
    rows = log.list(user="kim")
    assert [r["action"] for r in reversed(rows)] == ["sign_in", "role_changed", "sign_in"]
    assert rows[1]["detail"]["from"] == "viewer"

    async with web.web_client(role="viewer", user="lee", **{"X-Forwarded-For": "203.0.113.1, 198.51.100.20"}) as c:
        for _ in range(3):
            await c.get("/api/v1/me")
    (row,) = log.list(user="lee", action="sign_in")
    assert row["ip"] == "198.51.100.20" and row["detail"]["peer"] == PROXY  # for the log only, never for trust


async def test_the_audit_page_filters_pages_and_is_admin_only(web):
    for i in range(7):
        web.hub.audit.write(user="kim" if i % 2 else "lee", role="viewer", ip=None, action="event_patch", target=f"e{i}", ts=1000 + i)
    web.hub.audit.write(user="kim", role="viewer", ip=None, action="sign_in", ts=2000)
    async with web.web_client(role="admin", user="ann") as admin:
        page = (await admin.get("/api/v1/audit", params={"user": "kim", "action": "event_patch", "limit": 2})).json()
        assert [r["target"] for r in page["rows"]] == ["e5", "e3"] and page["next"]
        page2 = (await admin.get("/api/v1/audit", params={"user": "kim", "action": "event_patch", "limit": 2, "before": page["next"]})).json()
        assert [r["target"] for r in page2["rows"]] == ["e1"] and page2["next"] is None
        ranged = (await admin.get("/api/v1/audit", params={"from": "1002", "to": "1004", "action": "event_patch"})).json()
        assert [r["target"] for r in ranged["rows"]] == ["e3", "e2"]
        both = (await admin.get("/api/v1/audit", params={"action": "sign_in,event_patch", "user": "kim"})).json()
        assert len(both["rows"]) == 4 and {"kim", "lee", "ann"} <= set(both["users"]) and "event_patch" in both["actions"]
        assert both["keep_days"] == 180
    async with web.web_client(role="family", user="fay") as family:
        assert (await family.get("/api/v1/audit")).status_code == 403


async def test_the_retention_sweep_prunes_audit_rows_after_180_days(web):
    now = time.time()
    web.hub.audit.write(user="old", role="viewer", ip=None, action="sign_in", ts=now - 181 * 86400)
    web.hub.audit.write(user="new", role="viewer", ip=None, action="sign_in", ts=now - 179 * 86400)
    web.hub.retention.sweep(now)
    assert {r["user"] for r in web.hub.audit.list(action="sign_in")} == {"new"}
    assert audit_store.KEEP_DAYS == 180
