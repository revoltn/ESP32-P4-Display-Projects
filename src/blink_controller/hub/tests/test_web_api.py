"""The web listener as the web app uses it, and the events WebSockets for pages and displays."""

from __future__ import annotations

import asyncio
import io
import json
import time
from collections import Counter
from datetime import datetime, timezone

import pytest
from PIL import Image
from websockets.asyncio.client import connect

from blink_hub import sm2

from conftest import DEVICE_ID, DEVICE_KEY, VOLUME, Running

VIEWER = {"role": "viewer", "user": "kim"}
ADMIN = {"role": "admin", "user": "alex"}


def utc_ts(clip) -> int:
    return int(datetime.strptime(clip["utc"], "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc).timestamp())


async def populate(running: Running, card) -> None:
    summary = await running.sim(card)
    assert summary.filed == len(card.uploads)
    running.trust_proxy()


async def collect(ws, until, timeout: float = 15.0) -> list[dict]:
    """Read messages until ``until(messages)`` is true."""
    got: list[dict] = []
    loop = asyncio.get_running_loop()
    deadline = loop.time() + timeout
    while not until(got):
        remaining = deadline - loop.time()
        if remaining <= 0:
            raise AssertionError(f"timed out; received {[m.get('t') for m in got]}")
        got.append(json.loads(await asyncio.wait_for(ws.recv(), remaining)))
    return got


# ---- cameras and stills -----------------------------------------------------------------------------


async def test_cameras_carry_the_latest_still_status_and_unreviewed_count(running, card):
    await populate(running, card)
    per_camera = Counter(sm2.camera_id_for(c["camera"]) for c in card.uploads)
    newest = {}
    for c in card.uploads:
        cid = sm2.camera_id_for(c["camera"])
        newest[cid] = max(newest.get(cid, 0), utc_ts(c))

    async with running.web_client(**VIEWER) as web:
        body = (await web.get("/api/v1/cameras")).json()
        assert body["blink"] == "not_configured"
        cams = {c["id"]: c for c in body["cameras"]}
        assert set(cams) == set(per_camera) == {"front", "back_yard", "side", "doorbell"}
        orders = [c["order"] for c in body["cameras"]]
        assert orders == sorted(orders) and len(set(orders)) == 4  # each new camera goes to the end
        for cid, count in per_camera.items():
            cam = cams[cid]
            assert cam["unreviewed"] == count
            assert cam["last_motion"] == newest[cid]
            assert cam["online"] is None and cam["battery"] is None  # no Blink client: unknown, not false
            assert cam["still"]["source"] == "clip" and cam["still"]["etag"] == cam["still_etag"]

        url = cams["front"]["still"]["url"]
        full = await web.get(url)
        assert full.status_code == 200 and full.headers["content-type"] == "image/jpeg"
        assert full.headers["etag"] == f'"{cams["front"]["still_etag"]}"'
        assert full.headers["x-still-source"] == "clip"
        assert (await web.get(url, headers={"If-None-Match": full.headers["etag"]})).status_code == 304
        small = await web.get(url, params={"w": 320, "h": 180, "fit": "cover", "fmt": "webp"})
        assert small.headers["content-type"] == "image/webp"
        assert Image.open(io.BytesIO(small.content)).size == (320, 180)
        assert (await web.get("/api/v1/cameras/nobody/still")).status_code == 404


# ---- events -------------------------------------------------------------------------------------------


async def test_events_list_filters_and_cursor_paging(running, card):
    await populate(running, card)
    async with running.web_client(**VIEWER) as web:
        everything = (await web.get("/api/v1/events", params={"limit": 200})).json()
        events = everything["events"]
        assert len(events) == len(card.uploads) and everything["next_cursor"] is None
        assert [e["ts"] for e in events] == sorted((e["ts"] for e in events), reverse=True)
        first = events[0]
        assert first["kind"] == "motion" and first["source"] == "clip" and first["severity"] == "detection"
        assert first["clip"]["codec"] == "h264" and first["clip"]["has_audio"] is True
        assert first["clip"]["url"] == f"/api/v1/events/{first['id']}/clip" and first["thumb_url"]
        assert first["stills"] and all(s["url"].startswith("/api/v1/stills/st_") for s in first["stills"])
        assert first["start_local"].endswith("+10:00") and first["start"].endswith("Z")
        assert (first["pinned"], first["reviewed"], first["retain_until"] is not None) == (False, False, True)

        # Cursor paging: every event exactly once, in the same order.
        seen, cursor = [], None
        while True:
            page = (await web.get("/api/v1/events", params={"limit": 3, **({"cursor": cursor} if cursor else {})})).json()
            seen += [e["id"] for e in page["events"]]
            cursor = page["next_cursor"]
            if not cursor:
                break
        assert seen == [e["id"] for e in events]

        # Camera filter: one, a comma list, or the parameter repeated.
        fronts = (await web.get("/api/v1/events", params={"camera": "front"})).json()["events"]
        assert fronts and {e["camera_id"] for e in fronts} == {"front"}
        two = (await web.get("/api/v1/events", params={"camera": "front,side"})).json()["events"]
        repeated = (await web.get("/api/v1/events", params=[("camera", "front"), ("camera", "side")])).json()["events"]
        assert [e["id"] for e in two] == [e["id"] for e in repeated] and {e["camera_id"] for e in two} == {"front", "side"}

        # Time range: from inclusive, to exclusive; epoch seconds or ISO 8601.
        middle = events[len(events) // 2]
        since = (await web.get("/api/v1/events", params={"from": middle["start"]})).json()["events"]
        assert [e["id"] for e in since] == [e["id"] for e in events if e["ts"] >= middle["ts"]]
        until = (await web.get("/api/v1/events", params={"to": str(middle["ts"])})).json()["events"]
        assert [e["id"] for e in until] == [e["id"] for e in events if e["ts"] < middle["ts"]]

        # System events are a kind of their own.
        system = (await web.get("/api/v1/events", params={"kind": "system"})).json()["events"]
        assert "device_registered" in {e["code"] for e in system}
        assert all(e["kind"] == "system" for e in system)
        both = (await web.get("/api/v1/events", params={"kind": "all", "limit": 200})).json()["events"]
        assert len(both) == len(events) + len(system)

        assert (await web.get("/api/v1/events", params={"kind": "bogus"})).status_code == 400
        assert (await web.get("/api/v1/events", params={"cursor": "nonsense"})).status_code == 400
        assert (await web.get("/api/v1/events", params={"from": "yesterday"})).status_code == 400
        assert (await web.get("/api/v1/events/ev_NOPE")).status_code == 404


async def test_pin_needs_admin_and_reviewed_is_per_user(running, card):
    running.trust_proxy()
    _, outcome = await running.upload(card, "03-15-20_Front_001")
    await running.hub.pipeline.drain(60)
    event = outcome.answer.body["event"]
    url = f"/api/v1/events/{event}"
    async with running.web_client(**VIEWER) as viewer, running.web_client(**ADMIN) as admin:
        assert (await viewer.patch(url, json={"pinned": True})).status_code == 403
        reviewed = (await viewer.patch(url, json={"reviewed": True})).json()
        assert reviewed["reviewed"] is True and reviewed["reviewed_by"] == ["kim"]
        pinned = (await admin.patch(url, json={"pinned": True, "reviewed": True})).json()
        assert pinned["pinned"] is True and pinned["reviewed_by"] == ["kim", "alex"] and pinned["retain_until"] is None

        assert [e["id"] for e in (await viewer.get("/api/v1/events", params={"pinned": "true"})).json()["events"]] == [event]
        assert (await viewer.get("/api/v1/events", params={"reviewed": "false"})).json()["events"] == []
        assert (await viewer.get("/api/v1/cameras")).json()["cameras"][0]["unreviewed"] == 0

        undone = (await viewer.patch(url, json={"reviewed": False})).json()
        assert undone["reviewed_by"] == ["alex"]
        assert (await viewer.patch(url, json={"colour": "red"})).status_code == 422
        assert (await viewer.delete(url)).status_code == 403


async def test_clip_plays_with_range_requests_and_downloads(running, card):
    running.trust_proxy()
    clip, outcome = await running.upload(card, "00-10-05_Doorbell_001")
    await running.hub.pipeline.drain(60)
    event = outcome.answer.body["event"]
    data = card.file(clip["path"]).read_bytes()
    url = f"/api/v1/events/{event}/clip"
    async with running.web_client(**VIEWER) as web:
        whole = await web.get(url)
        assert whole.status_code == 200 and whole.content == data
        assert whole.headers["content-type"] == "video/mp4" and whole.headers["accept-ranges"] == "bytes"
        assert whole.headers["content-disposition"].startswith("inline")

        head = await web.get(url, headers={"Range": "bytes=0-99"})
        assert head.status_code == 206 and head.content == data[:100]
        assert head.headers["content-range"] == f"bytes 0-99/{len(data)}"
        tail = await web.get(url, headers={"Range": "bytes=-500"})
        assert tail.status_code == 206 and tail.content == data[-500:]
        middle = await web.get(url, headers={"Range": f"bytes=1000-{len(data) - 1}"})
        assert middle.status_code == 206 and middle.content == data[1000:]
        assert (await web.get(url, headers={"Range": f"bytes={len(data) + 10}-"})).status_code == 416

        saved = await web.get(url, params={"download": "1"})
        name = outcome.answer.body["path"].rsplit("/", 1)[1]
        assert saved.headers["content-disposition"].startswith("attachment") and name in saved.headers["content-disposition"]

        thumb = await web.get(f"/api/v1/events/{event}/thumb")
        assert thumb.status_code == 200 and Image.open(io.BytesIO(thumb.content)).format == "WEBP"
        still_id = (await web.get(f"/api/v1/events/{event}")).json()["stills"][0]["id"]
        still = await web.get(f"/api/v1/stills/{still_id}", params={"w": 200})
        assert still.status_code == 200 and Image.open(io.BytesIO(still.content)).width == 200


async def test_admin_deletes_an_event_and_the_display_is_not_asked_for_it_again(running, card):
    running.trust_proxy()
    clip, outcome = await running.upload(card, "03-15-20_Front_001")
    await running.hub.pipeline.drain(60)
    event = outcome.answer.body["event"]
    async with running.web_client(**ADMIN) as admin:
        assert (await admin.delete(f"/api/v1/events/{event}")).status_code == 204
        assert (await admin.get(f"/api/v1/events/{event}")).status_code == 404
    assert running.clip_files() == []
    assert not (running.share / "thumbs" / f"{event}.webp").exists()
    answer = await asyncio.to_thread(running.link().query, VOLUME, [(clip["path"], clip["size"])])
    assert answer.missing == [] and answer.partial == {}  # the ledger remembers: no second upload


async def test_system_page_shows_displays_share_versions_and_blink(running, card):
    await populate(running, card)
    async with running.web_client(**VIEWER) as web:
        system = (await web.get("/api/v1/system")).json()
    assert system["hub"]["version"] and "ffmpeg version" in system["hub"]["ffmpeg"]
    assert system["time"]["timezone"] == "Australia/Brisbane" and system["time"]["tz_posix"] == "AEST-10"
    share = system["share"]
    assert share["total_bytes"] > share["free_bytes"] > 0 and share["library_bytes"] > 0
    assert share["clips"] == share["events"] == len(card.uploads) and share["last_clip_at"].endswith("Z")
    assert share["cap_bytes"] == 200 * 1024**3
    assert system["blink"]["state"] == "not_configured"
    assert system["pipeline"]["stages"] == ["stills", "detection", "alerts", "doorbell"]
    (display,) = system["devices"]
    assert display["id"] == DEVICE_ID and display["firmware"] == "sim-0.1.0" and display["online"] is True
    assert display["status"]["usb"]["state"] in ("host_idle", "scanning", "uploading") and display["health"]["sd_ok"] is True
    assert system["config"]["version"] >= 1 and system["config"]["rejection"] is None


# ---- the display's log and figures ----------------------------------------------------------------------


async def test_display_log_and_wifi_figures_are_kept(running):
    """Every journal line goes into the display's log (only warnings become events); each heartbeat
    becomes one metrics row, and the drop count survives a display restart in the summary."""
    running.trust_proxy()
    dev_url = f"ws://127.0.0.1:{running.servers.device_port}/api/v1/device/ws"
    dev_headers = {"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}
    now = int(time.time())
    async with connect(dev_url, additional_headers=dev_headers, proxy=None) as display:
        assert json.loads(await display.recv())["t"] == "hello"
        lines = [
            {"t": "journal", "code": "wifi", "level": "warn", "ts": now - 60,
             "msg": "dropped: beacon timeout (200), -97 dBm (min -98/60s), up 3m12s; ps"},
            {"t": "journal", "code": "wifi", "level": "info", "ts": now - 30, "msg": "back after 30s (3 tries), -95 dBm, ch 12"},
            {"t": "journal", "code": "boot", "level": "info", "msg": "running (0.2.1-m3)"},   # no ts: hub time
        ]
        for line in lines:
            await display.send(json.dumps(line))
        statuses = [
            {"uptime": 100, "wifi": {"rssi": -95, "rssi_min": -98, "rssi_max": -94, "drops": 4, "down_s": 90, "ps": True},
             "live": {"active": False, "amp": False}, "heap": {"int_min": 150000}},
            {"uptime": 130, "wifi": {"rssi": -96, "rssi_min": -97, "rssi_max": -95, "drops": 6, "down_s": 120, "ps": True},
             "live": {"active": True, "amp": True}},
            # the display restarted: its counter starts again at 1
            {"uptime": 20, "wifi": {"drops": 1, "down_s": 10}, "live": {"active": False}},
        ]
        for st in statuses:
            await display.send(json.dumps({"t": "status", **st}))
        for _ in range(100):
            if running.hub.db.scalar("SELECT COUNT(*) FROM device_metrics") == 3 and \
                    running.hub.db.scalar("SELECT COUNT(*) FROM device_log") == 3:
                break
            await asyncio.sleep(0.05)

    async with running.web_client(role="family") as web:  # the journal: family and admin (a viewer: test_access)
        log = (await web.get(f"/api/v1/devices/{DEVICE_ID}/log")).json()
        assert [line["message"] for line in log["lines"]][1:] == [lines[1]["msg"], lines[0]["msg"]]   # newest first
        assert log["lines"][0]["code"] == "boot" and log["lines"][2]["level"] == "warn"
        warn_only = (await web.get(f"/api/v1/devices/{DEVICE_ID}/log", params={"level": "warn"})).json()
        assert [line["code"] for line in warn_only["lines"]] == ["wifi"]
        paged = (await web.get(f"/api/v1/devices/{DEVICE_ID}/log", params={"before": now - 45})).json()
        assert [line["message"] for line in paged["lines"]] == [lines[0]["msg"]]

        metrics = (await web.get(f"/api/v1/devices/{DEVICE_ID}/metrics", params={"hours": 1})).json()
        assert [p["rssi"] for p in metrics["points"]] == [-95, -96, None]
        assert [p["amp"] for p in metrics["points"]] == [0, 1, None] and metrics["points"][0]["ps"] == 1
        assert metrics["summary"] == {"samples": 3, "drops": 3, "rssi_avg": -95.5, "rssi_min": -98, "rssi_max": -95}
        assert (await web.get("/api/v1/devices/nope/log")).status_code == 404

    # only the warning became a system event
    codes = [r["code"] for r in running.hub.db.all("SELECT code FROM events WHERE kind='system' AND code LIKE 'device_wifi%'")]
    assert codes == ["device_wifi"]


# ---- the events sockets ---------------------------------------------------------------------------------


async def test_events_fan_out_to_web_pages_and_displays(running, card):
    running.trust_proxy("127.0.0.1/32")
    web_url = f"ws://127.0.0.1:{running.servers.web_port}/api/v1/ws"
    dev_url = f"ws://127.0.0.1:{running.servers.device_port}/api/v1/device/ws"
    dev_headers = {"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}

    async with connect(web_url, additional_headers={"Remote-User": "kim", "Remote-Role": "viewer"}, proxy=None) as page:
        assert json.loads(await page.recv())["t"] == "hello"
        async with connect(dev_url, additional_headers=dev_headers, proxy=None) as display:
            hello = json.loads(await display.recv())
            assert hello["t"] == "hello" and hello["config_etag"] == running.hub.config.etag
            online = await collect(page, lambda got: any(m["t"] == "device" for m in got))
            assert {"t": "device", "id": DEVICE_ID, "online": True} in online

            # The heartbeat lands on the system page; a card fault becomes a system event.
            await display.send(json.dumps({"t": "status", "uptime": 5, "usb": {"state": "host_idle", "idle_s": 30},
                                           "sd": {"ok": False, "fs": "exfat", "free_mb": 2000}, "clips": {"pending": 3}}))
            for _ in range(100):
                health = running.hub.devices.get(DEVICE_ID)["health"]
                if health:
                    break
                await asyncio.sleep(0.05)
            assert (health["sd_ok"], health["low_space"], health["pending"]) == (False, True, 3)
            codes = {r["code"] for r in running.hub.db.all("SELECT code FROM events WHERE kind='system'")}
            assert {"card_error", "card_low_space"} <= codes

            # A clip is filed: both hear about the event and the new still.
            _, outcome = await running.upload(card, "08-00-00_Doorbell_001")
            event = outcome.answer.body["event"]

            def has_still(got):
                return any(m["t"] == "still" and m["camera"] == "doorbell" for m in got)

            to_page = await collect(page, lambda got: has_still(got) and any(m["t"] == "event_updated" for m in got))
            to_display = await collect(display, has_still)
            for got in (to_page, to_display):
                motion = [m for m in got if m["t"] == "event" and m.get("kind") == "motion"]
                assert motion == [{"t": "event", "event": event, "kind": "motion", "camera": "doorbell", "ts": motion[0]["ts"], "src": "clip"}]
            assert {"t": "event_updated", "event": event, "change": "stills"} in to_page
            assert not {"event_updated", "device", "config_rejected"} & {m["t"] for m in to_display}
            etag = next(m for m in to_display if m["t"] == "still")["etag"]
            async with running.device_client() as dev:
                cams = (await dev.get("/api/v1/cameras")).json()["cameras"]
            assert next(c for c in cams if c["id"] == "doorbell")["still_etag"] == etag

            # A configuration change reaches both.
            running.hub.config.patch({"system": {"card": {"keep_days": 21}}}, if_match=None, actor="test")
            for ws in (page, display):
                got = await collect(ws, lambda got: any(m["t"] == "config_changed" for m in got))
                assert next(m for m in got if m["t"] == "config_changed")["etag"] == running.hub.config.etag

            # An admin command goes to that display only, and its answer is kept.
            async with running.web_client(**ADMIN, peer="127.0.0.1") as admin:
                sent = await admin.post(f"/api/v1/devices/{DEVICE_ID}/cmd", json={"op": "rescan"})
                assert sent.status_code == 202
                cmd = (await collect(display, lambda got: any(m["t"] == "cmd" for m in got)))[-1]
                assert cmd == {"t": "cmd", "id": sent.json()["id"], "op": "rescan"}
                await display.send(json.dumps({"t": "cmd_result", "id": cmd["id"], "ok": True, "detail": "scan started"}))
                for _ in range(50):
                    results = (await admin.get("/api/v1/devices")).json()["devices"][0]["cmd_results"]
                    if results:
                        break
                    await asyncio.sleep(0.05)
                assert results[-1]["id"] == cmd["id"] and results[-1]["ok"] is True

        # The display has gone: commands to it are refused.
        async with running.web_client(**ADMIN, peer="127.0.0.1") as admin:
            for _ in range(50):
                if not running.hub.devices.get(DEVICE_ID)["connected"]:
                    break
                await asyncio.sleep(0.05)
            assert (await admin.post(f"/api/v1/devices/{DEVICE_ID}/cmd", json={"op": "reboot"})).status_code == 409


async def test_a_display_that_says_nothing_for_too_long_is_closed(running, monkeypatch):
    """The hub's side of the 120 s silence rule, shortened."""
    from blink_hub import api_common

    original = api_common.run_socket

    async def quick(ws, hub, sub, *, on_text, silence_timeout):
        return await original(ws, hub, sub, on_text=on_text, silence_timeout=0.5 if silence_timeout else None)

    monkeypatch.setattr("blink_hub.api_device.run_socket", quick)  # looked up per connection

    url = f"ws://127.0.0.1:{running.servers.device_port}/api/v1/device/ws"
    async with connect(url, additional_headers={"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}, proxy=None) as ws:
        assert json.loads(await ws.recv())["t"] == "hello"
        with pytest.raises(Exception):
            while True:
                await asyncio.wait_for(ws.recv(), 5)
        assert ws.close_code == 1001
