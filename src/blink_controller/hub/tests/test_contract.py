"""The contract files match the code, and the code matches the messages in technical approach 4.3."""

from __future__ import annotations

import json

import pytest
import yaml
from pydantic import TypeAdapter, ValidationError

import export_contract
from blink_hub import messages


@pytest.fixture(scope="module")
def rendered() -> dict[str, str]:
    return export_contract.render()


def test_the_committed_contract_is_what_the_code_generates(rendered):
    """Fails when an API, message or config model changed without running tools/export_contract.py."""
    for name, text in rendered.items():
        on_disk = export_contract._read(export_contract.CONTRACT_DIR / name)
        assert on_disk is not None, f"{name} is missing: run tools/export_contract.py"
        assert on_disk == text, f"{name} is out of date: run tools/export_contract.py"


def test_device_openapi_documents_keys_400_and_the_events_socket(rendered):
    spec = yaml.safe_load(rendered["device-hub.openapi.yaml"])
    assert spec["security"] == [{"deviceId": [], "deviceKey": []}]
    assert spec["components"]["securitySchemes"]["deviceKey"]["name"] == "X-Api-Key"
    assert "HTTPValidationError" not in json.dumps(spec)  # 422 is reserved for "the clip failed a check"
    assert "/api/v1/device/ws" in spec["x-websockets"]
    put = spec["paths"]["/api/v1/clips/{path}"]["put"]
    assert {"200", "201", "202", "400", "409", "422", "503"} <= set(put["responses"])
    names = {p["name"].lower() for p in put["parameters"]}
    assert {"upload-length", "x-clip-crc32", "x-volume", "offset"} <= names
    for path in ("/api/v1/device/register", "/api/v1/device/config", "/api/v1/clips/query", "/api/v1/cameras",
                 "/api/v1/cameras/{camera_id}/still", "/api/v1/cameras/{camera_id}/still/refresh"):
        assert path in spec["paths"], path


def test_config_schema_has_the_three_trees(rendered):
    schema = json.loads(rendered["config.schema.json"])
    assert set(schema["properties"]) == {"version", "system", "esp_devices", "webapp"}
    assert schema["additionalProperties"] is False


def test_every_message_in_the_schema_requires_t(rendered):
    schema = json.loads(rendered["ws-messages.schema.json"])
    for name in ("StatusMsg", "HelloMsg", "StillMsg", "EventMsg", "CmdMsg", "ConfigChangedMsg"):
        assert "t" in schema["$defs"][name]["required"], name


# ---- the examples in technical approach 4.3, verbatim ----------------------------------------------

DEVICE_TO_HUB = [
    {"t": "status", "uptime": 8123,
     "heap": {"int_free": 104000, "int_min": 88000, "dma_largest": 30000, "psram_free": 15200000},
     "wifi": {"rssi": -52},
     "usb": {"state": "host_idle", "idle_s": 412},
     "sd": {"ok": True, "fs": "exfat", "free_mb": 118000},
     "clips": {"pending": 0, "uploaded": 1284, "failed": 0},
     "live": {"active": False}},
]

HUB_TO_DEVICE = [
    {"t": "still", "camera": "front", "etag": "a1b2"},
    {"t": "alert", "camera": "front", "kind": "motion", "ts": 1795000000, "event": "ev_01J"},
    {"t": "alert", "camera": "front", "kind": "motion", "ts": 1795000000, "event": "ev_01J", "label": "person",
     "title": "Person at Front door", "still": "st_01J", "etag": "3f2a9c01d4be", "rule": "people"},
    {"t": "doorbell", "camera": "door", "ts": 1795000100},
    {"t": "motion", "camera": "door", "ts": 1795000101},
    {"t": "event", "event": "ev_01J", "kind": "motion", "camera": "front", "ts": 1795000000, "src": "clip", "fresh": True},
    {"t": "config_changed", "etag": "9f3c"},
    {"t": "live", "sid": "s1", "state": "starting", "reason": ""},
    {"t": "live", "sid": "s1", "state": "error", "reason": "camera offline"},
    {"t": "blink", "state": "needs_login"},
    {"t": "cmd", "id": 7, "op": "reboot"},
    {"t": "cmd", "id": 8, "op": "cleanup"},
]


@pytest.mark.parametrize("msg", DEVICE_TO_HUB)
def test_the_design_heartbeat_is_understood(msg):
    parsed = TypeAdapter(messages.DeviceToHub).validate_python(msg)
    assert isinstance(parsed, messages.StatusMsg) and parsed.usb.state == "host_idle"


def test_newer_firmware_may_add_fields():
    parsed = TypeAdapter(messages.DeviceToHub).validate_python({"t": "status", "uptime": 1, "new_figure": {"x": 1}})
    assert parsed.model_extra == {"new_figure": {"x": 1}}


@pytest.mark.parametrize("msg", HUB_TO_DEVICE, ids=lambda m: f"{m['t']}-{len(m)}")
def test_the_design_hub_messages_round_trip(msg):
    adapter = TypeAdapter(messages.HubToDevice)
    parsed = adapter.validate_python(msg)
    assert json.loads(parsed.model_dump_json(exclude_none=True)) == msg


def test_the_hub_never_sends_fields_outside_the_contract():
    with pytest.raises(ValidationError):
        messages.StillMsg(camera="front", etag="a1b2", surprise=1)


# ---- N1: alerts ------------------------------------------------------------------------------------------


def test_the_alert_message_keeps_to_the_firmware_limits(rendered):
    """Old firmware fails a whole message on a key of 24 characters or more; the display's buffer is 4096 bytes."""
    schema = json.loads(rendered["ws-messages.schema.json"])
    keys = set(schema["$defs"]["AlertMsg"]["properties"])
    assert {"t", "camera", "kind", "ts", "event", "label", "title", "still", "etag", "rule"} == keys
    assert max(len(k) for k in keys) < 24
    assert schema["$defs"]["AlertMsg"]["required"] == ["t", "camera", "kind", "ts", "event"]  # the new members are optional
    worst = messages.AlertMsg(camera="c" * 64, kind="doorbell", ts=1795000000, event="ev_" + "0" * 26, label="vehicle", title="é" * 96,
                              still="st_" + "0" * 26, etag="f" * 12, rule="r" * 64)
    assert len(worst.model_dump_json(exclude_none=True).encode()) < 700
    with pytest.raises(ValidationError):
        messages.AlertMsg(camera="c", kind="motion", ts=1, event="e", title="x" * 97)
    assert "analysis" in schema["$defs"]["EventUpdatedMsg"]["properties"]["change"]["enum"]


def test_the_alert_routes_and_the_event_picture_are_in_the_contract(rendered):
    device = yaml.safe_load(rendered["device-hub.openapi.yaml"])
    assert "/api/v1/events/{event_id}/still" in device["paths"]
    cams = device["components"]["schemas"]["DeviceCamera"]["properties"]
    assert {"last_alert", "armed"} <= set(cams)
    web = yaml.safe_load(rendered["web-api.openapi.yaml"])
    for path, method in (("/api/v1/alerts", "get"), ("/api/v1/alerts/state", "get"), ("/api/v1/alerts/snooze", "post"),
                         ("/api/v1/alerts/snooze/{scope}", "delete"), ("/api/v1/alerts/targets/{name}/test", "post"),
                         ("/api/v1/events/mark-all-reviewed", "post")):
        assert method in web["paths"][path], (path, method)
    params = {p["name"] for p in web["paths"]["/api/v1/events"]["get"]["parameters"]}
    assert {"label", "unread"} <= params


def test_the_config_schema_has_the_alert_settings(rendered):
    schema = json.loads(rendered["config.schema.json"])["$defs"]
    assert {"name", "labels", "kinds", "in_app", "external", "body"} <= set(schema["AlertRuleCfg"]["properties"])
    assert {"max_age_s", "max_per_hour"} == set(schema["AlertsCfg"]["properties"])
    assert {"enabled", "min_score", "strong_score", "min_frames", "max_frames", "budget_s", "ignore_static"} == set(schema["ObjectsCfg"]["properties"])
    assert {"banner", "banner_s", "chime", "chime_volume", "quiet", "cameras", "ring_s", "hl_s"} == set(schema["EspAlertsCfg"]["properties"])
    assert "alerts" in schema["SystemCfg"]["properties"] and "alerts" in schema["EspDeviceCfg"]["properties"]
