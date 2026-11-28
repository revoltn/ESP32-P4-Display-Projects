"""Redaction of saved JSON, console lines and log records."""

from __future__ import annotations

import json
import logging

import fake_blink
import pytest

from h1_blink import redact
from h1_blink.redact import Redactor, classify, scrub_patterns

PLANTED = {
    "account_id": 310101,
    "client_id": 720202,
    "user": {"id": 930303, "email": "owner@example.test", "phone_number": "+61 400 000 000"},
    "access_token": "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.c2lnbmF0dXJl",
    "refresh_token": "Zm9vYmFyYmF6cXV4MTIzNDU2Nzg5MEFCQ0RFRkdISUo",
    "liveview_token": "LiveViewTokenForTests01",
    "server": "immis://3.104.7.9:443/CONNTEST00001__IMDS_G8T1TEST00000001?client_id=4242",
    "hardware_id": "0F0E0D0C-0B0A-4908-8706-050403020100",
    "location": {"lat": -27.4698, "lng": 153.0251, "street": "12 Example Street"},
    "wifi": {"ssid": "HomeNet", "local_ip": "192.168.1.20", "mac_address": "AA:BB:CC:DD:EE:FF"},
    "notification_key": "fcm-registration-value",
    "nested": {"credentials": {"anything": "inside-a-secret-subtree", "more": [1, "two"]}},
}
MUST_NOT_APPEAR = [
    "310101", "720202", "930303", "owner@example.test", "+61 400", "eyJhbGci",
    "Zm9vYmFy", "LiveViewTokenForTests01", "3.104.7.9", "CONNTEST00001", "G8T1TEST",
    "0F0E0D0C", "-27.4698", "153.0251", "12 Example Street", "HomeNet", "192.168.1.20",
    "AA:BB:CC", "fcm-registration-value", "inside-a-secret-subtree", "two",
]


def test_planted_secrets_do_not_survive():
    text = json.dumps(Redactor().document(PLANTED))
    for secret in MUST_NOT_APPEAR:
        assert secret not in text, secret
    # The shape of the relay address is still readable: an IP, port 443, a serial slot.
    assert "immis://<ipv4>:443/<conn>__IMDS_<serial>?client_id=<v>" in text


def test_a_home_screen_keeps_what_the_report_needs_and_nothing_that_identifies():
    raw = fake_blink.default_homescreen()
    redacted = Redactor().document(raw)
    text = json.dumps(redacted)
    for value in (fake_blink.ACCOUNT, fake_blink.NETWORK, fake_blink.SYNC_MODULE,
                  fake_blink.CAM_OUTDOOR4, fake_blink.DOORBELL):
        assert str(value) not in text
    for serial in fake_blink.SERIALS.values():
        assert serial not in text
    for name in ("Driveway", "Front Door", "12 Example Street", "Hallway Module"):
        assert name not in text

    camera = redacted["cameras"][0]
    assert camera["type"] == "sedona" and camera["status"] == "done" and camera["battery"] == "ok"
    assert camera["signals"] == {"lfr": 5, "wifi": 4, "temp": 71, "battery": 3}
    assert camera["updated_at"] == "2026-11-20T01:02:03+00:00"
    assert redacted["doorbells"][0]["fw_version"] == "12.80"
    assert redacted["sync_modules"][0]["fw_version"] == "4.5.11"
    assert redacted["networks"][0]["time_zone"] == "Australia/Brisbane"
    assert redacted["networks"][0]["armed"] is True
    # Identifiers stay joinable: a camera's network_id is its network's id.
    assert camera["network_id"] == redacted["networks"][0]["id"]
    assert camera["network_id"].startswith("<id-")
    # The thumbnail reference keeps its form and its timestamp, without the ids.
    assert camera["thumbnail"].endswith("/thumbnail/thumbnail.jpg?ts=1700000000&ext=")
    assert "/accounts/<id-" in camera["thumbnail"] and "/sedona/<id-" in camera["thumbnail"]


def test_names_are_kept_only_on_request():
    raw = fake_blink.default_homescreen()
    kept = Redactor(keep_names=True).document(raw)
    assert kept["cameras"][0]["name"] == "Driveway"
    assert str(fake_blink.CAM_OUTDOOR4) not in json.dumps(kept)


def test_a_camera_named_like_a_status_value_does_not_eat_the_status():
    raw = {"cameras": [{"id": 600001, "name": "online", "status": "online", "type": "sedona"}]}
    redacted = Redactor().document(raw)
    assert redacted["cameras"][0]["name"] == "<name-1>"
    assert redacted["cameras"][0]["status"] == "online"


def test_short_identifiers_do_not_rewrite_timestamps():
    raw = {"id": 2026, "created_at": "2026-11-20T01:02:03+00:00", "note": "seen in 2026"}
    redacted = Redactor().document(raw)
    assert redacted["id"] == "<id-1>"
    assert redacted["created_at"] == "2026-11-20T01:02:03+00:00"


def test_firmware_versions_are_not_mistaken_for_addresses():
    redacted = Redactor().document({"fw_version": "10.61.2.1", "note": "seen at 10.61.2.1"})
    assert redacted["fw_version"] == "10.61.2.1"
    assert redacted["note"] == "seen at <ipv4>"


@pytest.mark.parametrize(
    "key,kind",
    [
        ("id", "id"), ("network_id", "id"), ("syncModuleId", "id"), ("camera_ids", "id"),
        ("account", "id"), ("serial", "serial"), ("sm_serial", "serial"),
        ("mac_address", "serial"), ("device_identifier", "serial"), ("hardware_id", "serial"),
        ("liveview_token", "secret"), ("Authorization", "secret"), ("pin", "secret"),
        ("notification_key", "secret"), ("code_verifier", "secret"), ("email", "address"),
        ("local_ip", "address"), ("ssid", "address"), ("username", "address"),
        ("name", "name"), ("camera_name", "name"),
        ("status_code", None), ("code", None), ("type", None), ("fw_version", None),
        ("battery", None), ("thumbnail", None), ("ping", None), ("typing", None),
    ],
)
def test_key_classification(key, kind):
    assert classify(key) == kind


@pytest.mark.parametrize(
    "text,expected",
    [
        ("GET https://rest-prsg.immedia-semi.com/api/v3/accounts/310101/homescreen",
         "GET https://<host>.immedia-semi.com/api/v3/accounts/<id>/homescreen"),
        ("Authorization: Bearer abc.DEF-123_xyz", "Authorization: Bearer <token>"),
        ("mail owner@example.test now", "mail <email> now"),
        ("from 203.0.113.9 port 443", "from <ipv4> port 443"),
        ("id 0f0e0d0c-0b0a-4908-8706-050403020100", "id <uuid>"),
        ("serial G8T1-9500-1234-ABCD seen", "serial <serial> seen"),
        ("serial G8T1TEST00000001 seen", "serial <serial> seen"),
        ("digest 0123456789abcdef0123456789abcdef", "digest <opaque>"),
        ("https://applinks.blink.com/signin/callback?code=SECRET&state=ALSOSECRET",
         "https://<host>.blink.com/signin/callback?code=<v>&state=<v>"),
        ("immedia-blink://applinks.blink.com/signin/callback?code=SECRET",
         "immedia-blink://<host>.blink.com/signin/callback?code=<v>"),
        ("/network/45001/camera/600001/thumbnail", "/network/<id>/camera/<id>/thumbnail"),
    ],
)
def test_shape_based_redaction(text, expected):
    assert scrub_patterns(text) == expected


def test_file_names_made_by_the_tool_pass_through_console_scrubbing():
    line = "Saved: out/live_madmachinations_cam-1_2026-11-21_10-15-00.ts (1,234,567 bytes)"
    assert redact.REGISTRY.scrub(line, free_text=False) == line


def test_registry_scrubs_known_values_anywhere(fresh_registry):
    fresh_registry.add("refresh-token-value-123")
    fresh_registry.add(310101, "id")
    fresh_registry.add_document({"cameras": [{"id": 600001, "serial": "ZZTOPSERIAL01"}]})
    text = fresh_registry.scrub(
        "token refresh-token-value-123 for account 310101, camera 600001 (ZZTOPSERIAL01), 6000012"
    )
    for secret in ("refresh-token-value-123", "310101", "ZZTOPSERIAL01"):
        assert secret not in text
    assert "600001 " not in text and "6000012" in text  # only whole numbers are replaced


def test_library_log_records_are_scrubbed_and_lose_their_traceback(fresh_registry):
    fresh_registry.add("tok-SECRET-1")
    record = logging.LogRecord(
        "blinkpy.auth", logging.ERROR, __file__, 1,
        "Connection error. Endpoint %s possibly down. token=%s",
        ("https://rest-prsg.immedia-semi.com/network/45001/camera/600001/config", "tok-SECRET-1"),
        exc_info=(ValueError, ValueError("https://secret.example/?token=abc"), None),
    )
    assert redact.RedactingFilter().filter(record) is True
    message = record.getMessage()
    assert "tok-SECRET-1" not in message and "45001" not in message and "prsg" not in message
    assert "/network/<id>/camera/<id>/config" in message
    assert record.exc_info is None
