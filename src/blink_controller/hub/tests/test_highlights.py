"""Tile highlights (2026-11-28): the per-camera settings, the fresh-clip flag on `event`, and the viewers' copy.

The immediate-movement message (`motion`) is tested with the push service in test_push.py.
"""

from __future__ import annotations

import json
import time

import pytest
from pydantic import TypeAdapter, ValidationError

from blink_hub import messages
from blink_hub.config_models import CameraCfg, EspAlertsCfg
from blink_hub.events import FRESH_CLIP_S

from conftest import Running


def drain(sub) -> list[dict]:
    out = []
    while not sub.queue.empty():
        out.append(json.loads(sub.queue.get_nowait()))
    return out


# ---- the settings ------------------------------------------------------------------------------------------------


def test_a_camera_highlights_default_to_on_for_30_seconds_each():
    h = CameraCfg(id="front", name="Front").highlights
    assert [(x.on, x.s) for x in (h.doorbell, h.motion, h.clip)] == [(True, 30)] * 3
    assert EspAlertsCfg().ring_s == 30 and EspAlertsCfg().hl_s == 30


@pytest.mark.parametrize("seconds", [4, 301, 0])
def test_highlight_seconds_are_limited_to_5_to_300(seconds):
    with pytest.raises(ValidationError):
        CameraCfg(id="front", name="Front", highlights={"clip": {"on": True, "s": seconds}})
    ok = CameraCfg(id="front", name="Front", highlights={"clip": {"on": False, "s": 300}, "doorbell": {"s": 5}})
    assert ok.highlights.clip.on is False and ok.highlights.clip.s == 300 and ok.highlights.doorbell.s == 5
    with pytest.raises(ValidationError):
        CameraCfg(id="front", name="Front", highlights={"clip": {"loud": True}})  # unknown keys are refused


async def test_the_cameras_lists_carry_each_cameras_highlight_seconds_on_both_listeners(running: Running):
    hub = running.hub
    running.trust_proxy()
    hub.config.patch({"system": {"cameras": [
        {"id": "door", "name": "Door", "type": "doorbell", "highlights": {"doorbell": {"on": True, "s": 45}, "clip": {"on": False, "s": 30}}},
        {"id": "yard", "name": "Yard", "highlights": {"doorbell": {"on": True, "s": 20}, "motion": {"on": True, "s": 12}, "clip": {"on": True, "s": 90}}},
        {"id": "gate", "name": "Gate"},
    ]}}, if_match=None, actor="test")
    async with running.web_client(role="viewer") as web, running.device_client() as dev:
        for client in (web, dev):
            cams = {c["id"]: c for c in (await client.get("/api/v1/cameras")).json()["cameras"]}
            assert cams["door"]["hl"] == {"bell_s": 45, "mov_s": 30, "clip_s": 0}
            assert cams["yard"]["hl"] == {"bell_s": 0, "mov_s": 12, "clip_s": 90}  # a bell only on a doorbell camera
            assert cams["gate"]["hl"] == {"bell_s": 0, "mov_s": 30, "clip_s": 30}
        # a viewer reads it, though GET /config is for admins
        assert (await web.get("/api/v1/config")).status_code == 403


async def test_the_display_config_and_an_admin_patch_carry_the_per_camera_block(running: Running):
    running.trust_proxy()
    async with running.web_client(role="admin") as admin, running.device_client() as dev:
        etag = (await admin.get("/api/v1/config")).json()["etag"]
        patched = await admin.patch("/api/v1/config", headers={"If-Match": etag}, json={"system": {"cameras": [
            {"id": "front", "name": "Front", "highlights": {"motion": {"on": False, "s": 60}}}]}})
        assert patched.status_code == 200
        cams = (await dev.get("/api/v1/device/config")).json()["system"]["cameras"]
        assert cams[0]["highlights"]["motion"] == {"on": False, "s": 60}
        assert cams[0]["highlights"]["clip"] == {"on": True, "s": 30}
        bad = await admin.patch("/api/v1/config", headers={"If-Match": patched.json()["etag"]},
                                json={"system": {"cameras": [{"id": "front", "name": "Front", "highlights": {"clip": {"s": 1}}}]}})
        assert bad.status_code == 422


# ---- the fresh-clip flag on `event` ------------------------------------------------------------------------------


async def announced(running: Running, card, *, ended_ago: float | None, kind: str | None = None) -> dict:
    """File a real clip, then re-announce its event as if it ended `ended_ago` seconds ago."""
    _, outcome = await running.upload(card, "08-00-00_Doorbell_001")
    event = outcome.answer.body["event"]
    now = time.time()
    if ended_ago is not None:
        running.hub.db.execute("UPDATE events SET ts=?, end_ts=? WHERE id=?", (now - ended_ago - 12, now - ended_ago, event))
    if kind:
        running.hub.db.execute("UPDATE events SET kind=? WHERE id=?", (kind, event))
    sub = running.hub.bus.subscribe("device")
    running.hub.events.announce(event)
    (msg,) = [m for m in drain(sub) if m["t"] == "event"]
    return msg


async def test_a_clip_that_ended_a_moment_ago_is_fresh_and_a_backlog_clip_is_not(running: Running, card):
    fresh = await announced(running, card, ended_ago=20)
    assert fresh["src"] == "clip" and fresh["fresh"] is True and fresh["kind"] == "motion"
    assert all(len(k) < 24 for k in fresh)
    edge = await announced(running, card, ended_ago=FRESH_CLIP_S - 10)
    assert edge.get("fresh") is True
    old = await announced(running, card, ended_ago=FRESH_CLIP_S + 30)
    assert old["src"] == "clip" and "fresh" not in old
    ancient = await announced(running, card, ended_ago=None)  # the card's own clip times are long past
    assert "fresh" not in ancient


async def test_a_doorbell_kind_clip_or_a_system_event_is_never_fresh(running: Running, card):
    bell = await announced(running, card, ended_ago=10, kind="doorbell")
    assert bell["kind"] == "doorbell" and "fresh" not in bell
    sub = running.hub.bus.subscribe("web")
    running.hub.events.record_system("test", "a system event")
    (system,) = [m for m in drain(sub) if m["t"] == "event"]
    assert "fresh" not in system and "src" not in system


async def test_a_push_press_event_says_it_came_from_push(running: Running):
    sub = running.hub.bus.subscribe("device")
    running.hub.config.patch({"system": {"cameras": [{"id": "door", "name": "Door", "type": "doorbell"}]}}, if_match=None, actor="test")
    running.hub.events.record_push_event(camera_id="door", kind="doorbell", ts=time.time())
    (msg,) = [m for m in drain(sub) if m["t"] == "event"]
    assert msg["src"] == "push" and "fresh" not in msg


# ---- the `motion` message in the contract ------------------------------------------------------------------------


def test_the_motion_message_is_short_and_goes_to_displays_and_web_pages():
    msg = messages.MotionMsg(camera="c" * 64, ts=1795000000)
    assert json.loads(msg.model_dump_json(exclude_none=True)) == {"t": "motion", "camera": "c" * 64, "ts": 1795000000}
    assert max(len(k) for k in messages.MotionMsg.model_fields) < 24
    for adapter in (TypeAdapter(messages.HubToDevice), TypeAdapter(messages.HubToWeb)):
        assert isinstance(adapter.validate_python({"t": "motion", "camera": "door", "ts": 1}), messages.MotionMsg)
    assert "motion" in messages.DEVICE_TYPES and "motion" in messages.WEB_TYPES
    with pytest.raises(ValidationError):
        messages.MotionMsg(camera="door", ts=1, surprise=1)
