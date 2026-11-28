"""The configuration document: schema, ETag, history, merge patch, hand edits, secrets."""

from __future__ import annotations

import json
import time

import pytest

from blink_hub.config import ConfigConflict, ConfigInvalid, ConfigStore, SecretsStore, merge_patch
from blink_hub.config_models import ConfigDoc

from conftest import DEVICE_ID, read_json


def make_store(tmp_path, keep: int = 50) -> ConfigStore:
    store = ConfigStore(tmp_path / "share" / "config", default_timezone="Australia/Brisbane", history_keep=keep)
    store.load()
    return store


def hand_edit(store: ConfigStore, mutate) -> None:
    """Change config.json the way a person with a text editor on the NAS would."""
    data = read_json(store.path)
    mutate(data)
    time.sleep(0.02)  # make sure the file's time stamp moves
    store.path.write_text(json.dumps(data, indent=2), encoding="utf-8")


# ---- the store ---------------------------------------------------------------------------------------


def test_first_start_writes_the_document_with_three_trees_and_the_default_zone(tmp_path):
    store = make_store(tmp_path)
    data = read_json(store.path)
    assert set(data) == {"version", "system", "esp_devices", "webapp"}
    assert data["version"] == 1
    assert data["system"]["timezone"] == "Australia/Brisbane"
    assert data["system"]["retention"] == {"alert_days": 30, "detection_days": 10, "share_cap_gb": 200.0}
    assert data["webapp"]["default_role"] == "none" and data["webapp"]["trusted_proxies"] == []
    assert (store.history_dir / "config-000001.json").exists()


def test_merge_patch_follows_rfc_7396():
    target = {"a": {"b": 1, "c": 2}, "list": [1, 2], "gone": True}
    patch = {"a": {"b": 9, "c": None}, "list": [3], "gone": None, "new": {"x": 1}}
    assert merge_patch(target, patch) == {"a": {"b": 9}, "list": [3], "new": {"x": 1}}
    assert target == {"a": {"b": 1, "c": 2}, "list": [1, 2], "gone": True}  # the input is not changed


def test_patch_with_the_current_etag_saves_a_numbered_version(tmp_path):
    store = make_store(tmp_path)
    before = store.etag
    snap = store.patch({"system": {"retention": {"detection_days": 14}}}, if_match=before, actor="test")
    assert snap.version == 2 and snap.etag != before
    assert store.doc.system.retention.detection_days == 14
    assert store.doc.system.retention.alert_days == 30  # untouched keys keep their values
    assert read_json(store.path)["system"]["retention"]["detection_days"] == 14
    assert read_json(store.history_dir / "config-000002.json")["version"] == 2
    assert [v["version"] for v in store.history()] == [2, 1]


def test_patch_with_a_stale_etag_is_a_conflict_and_changes_nothing(tmp_path):
    store = make_store(tmp_path)
    stale = store.etag
    store.patch({"system": {"push_events": True}}, if_match=stale, actor="first")
    with pytest.raises(ConfigConflict) as caught:
        store.patch({"system": {"push_events": False}}, if_match=stale, actor="second")
    assert caught.value.current_etag == store.etag
    assert store.doc.system.push_events is True and store.snapshot.version == 2


@pytest.mark.parametrize(
    "patch, where",
    [
        ({"system": {"timezone": "Mars/Olympus"}}, "system.timezone"),
        ({"system": {"retention": {"detection_days": 0}}}, "system.retention.detection_days"),
        ({"system": {"retentoin": {}}}, "system.retentoin"),  # a typo is refused, not ignored
        ({"webapp": {"trusted_proxies": ["not-an-address"]}}, "webapp.trusted_proxies"),
        ({"webapp": {"default_role": "admin"}}, "webapp.default_role"),
        ({"system": {"zones": [{"id": "z", "camera_id": "front", "name": "Z", "polygon": [[0, 0], [1.2, 0], [1, 1]]}]}}, "system.zones.0.polygon"),
        ({"system": {"cameras": [{"id": "a", "name": "A"}, {"id": "a", "name": "B"}]}}, "system"),
        ({"esp_devices": {"bad id!": {}}}, "esp_devices"),
    ],
)
def test_invalid_changes_are_refused_and_the_file_is_untouched(tmp_path, patch, where):
    store = make_store(tmp_path)
    on_disk = store.path.read_bytes()
    with pytest.raises(ConfigInvalid) as caught:
        store.patch(patch, if_match=store.etag, actor="test")
    assert any(err["loc"].startswith(where) for err in caught.value.errors), caught.value.errors
    assert store.path.read_bytes() == on_disk and store.snapshot.version == 1


def test_a_credential_pasted_into_the_shared_file_is_refused(tmp_path):
    store = make_store(tmp_path)
    with pytest.raises(ConfigInvalid):
        store.patch({"system": {"share_network_path": "smb://kim:hunter2@nas/share"}}, if_match=None, actor="test")
    with pytest.raises(ConfigInvalid):
        store.patch({"webapp": {"public_url": "https://user:pw@cams.example.org"}}, if_match=None, actor="test")


def test_only_the_last_n_versions_are_kept(tmp_path):
    store = make_store(tmp_path, keep=3)
    for days in range(11, 17):
        store.patch({"system": {"retention": {"detection_days": days}}}, if_match=store.etag, actor="test")
    assert [v["version"] for v in store.history()] == [7, 6, 5]


def test_rollback_makes_an_old_version_current_as_a_new_version(tmp_path):
    store = make_store(tmp_path)
    store.patch({"system": {"retention": {"detection_days": 20}}}, if_match=None, actor="test")
    snap = store.rollback(1, actor="test")
    assert snap.version == 3 and store.doc.system.retention.detection_days == 10


def test_a_valid_hand_edit_becomes_the_next_version(tmp_path):
    store = make_store(tmp_path)
    seen = []
    store.on_change.append(lambda snap, actor: seen.append((snap.version, actor)))
    hand_edit(store, lambda d: d["system"]["card"].update(keep_days=45))
    assert store.check_disk() == "accepted"
    assert store.doc.system.card.keep_days == 45 and store.snapshot.version == 2
    assert seen == [(2, "hand edit")]
    assert (store.history_dir / "config-000002.json").exists()
    assert store.check_disk() == "unchanged"


def test_an_invalid_hand_edit_is_reported_and_the_last_good_version_stays(tmp_path):
    store = make_store(tmp_path)
    good = store.etag
    rejected = []
    store.on_reject.append(rejected.append)

    hand_edit(store, lambda d: d["system"].update(timezone="Nowhere/Land"))
    assert store.check_disk() == "rejected"
    assert store.etag == good and store.doc.system.timezone == "Australia/Brisbane"
    assert len(rejected) == 1 and rejected[0].source == "hand_edit"
    assert "system.timezone" in store.error_path.read_text(encoding="utf-8")
    assert store.check_disk() == "unchanged"  # reported once, not on every poll
    assert len(rejected) == 1

    store.path.write_text("{ this is not json", encoding="utf-8")
    assert store.check_disk() == "rejected"
    assert store.etag == good

    # A later save through the API replaces the bad file with the good document.
    store.patch({"system": {"push_events": True}}, if_match=good, actor="test")
    assert read_json(store.path)["system"]["push_events"] is True
    assert store.rejection is None and not store.error_path.exists()


def test_fixing_a_rejected_hand_edit_is_accepted(tmp_path):
    store = make_store(tmp_path)
    hand_edit(store, lambda d: d["system"]["card"].update(keep_days=-1))
    assert store.check_disk() == "rejected"
    hand_edit(store, lambda d: d["system"]["card"].update(keep_days=60))
    assert store.check_disk() == "accepted"
    assert store.doc.system.card.keep_days == 60 and not store.error_path.exists()


def test_a_deleted_file_is_written_back(tmp_path):
    store = make_store(tmp_path)
    store.path.unlink()
    assert store.check_disk() == "restored"
    assert read_json(store.path)["version"] == 1


def test_restart_with_a_broken_file_runs_on_the_last_good_version(tmp_path):
    store = make_store(tmp_path)
    store.patch({"system": {"card": {"keep_days": 21}}}, if_match=None, actor="test")
    store.path.write_text('{"version": 9, "system": {"timezone": 5}}', encoding="utf-8")
    again = make_store(tmp_path)
    assert again.doc.system.card.keep_days == 21 and again.snapshot.version == 2
    assert again.rejection is not None and again.rejection.source == "startup"


def test_an_edit_made_while_the_hub_was_stopped_is_picked_up_at_start(tmp_path):
    store = make_store(tmp_path)
    hand_edit(store, lambda d: d["system"]["card"].update(keep_days=33))
    again = make_store(tmp_path)
    assert again.doc.system.card.keep_days == 33 and again.snapshot.version == 2


def test_secrets_live_in_the_private_folder_and_are_referenced_by_name(tmp_path):
    secrets = SecretsStore(tmp_path / "data" / "secrets.json")
    secrets.load()
    secrets.set("apprise_slack", "slack://xoxb-not-a-real-token/alerts")
    secrets.set_device_key("display-1", "k1")
    again = SecretsStore(tmp_path / "data" / "secrets.json")
    again.load()
    assert again.get("apprise_slack") == "slack://xoxb-not-a-real-token/alerts"
    assert again.names() == ["apprise_slack"] and again.device_key("display-1") == "k1"

    store = make_store(tmp_path)
    store.patch({"system": {"alert_targets": [{"name": "slack", "secret": "apprise_slack"}]}}, if_match=None, actor="test")
    assert "xoxb" not in store.path.read_text(encoding="utf-8")


def test_the_schema_is_exportable_and_describes_the_three_trees():
    schema = ConfigDoc.model_json_schema()
    assert set(schema["properties"]) == {"version", "system", "esp_devices", "webapp"}


# ---- through the two APIs ------------------------------------------------------------------------------


async def test_web_config_get_and_patch_with_etag(running):
    running.trust_proxy()
    async with running.web_client(role="admin") as web:
        got = await web.get("/api/v1/config")
        assert got.status_code == 200
        etag = got.headers["etag"]
        assert etag == f'"{got.json()["etag"]}"'
        assert (await web.get("/api/v1/config", headers={"If-None-Match": etag})).status_code == 304

        patch = {"system": {"share_network_path": "\\\\nas\\share\\Blink"}}
        assert (await web.patch("/api/v1/config", json=patch)).status_code == 428  # If-Match is required
        ok = await web.patch("/api/v1/config", json=patch, headers={"If-Match": etag})
        assert ok.status_code == 200 and ok.json()["config"]["system"]["share_network_path"] == "\\\\nas\\share\\Blink"
        assert ok.headers["etag"] != etag

        stale = await web.patch("/api/v1/config", json={"system": {"push_events": True}}, headers={"If-Match": etag})
        assert stale.status_code == 412 and stale.json()["etag"] == ok.json()["etag"]

        bad = await web.patch("/api/v1/config", json={"system": {"timezone": "Nope/Nope"}}, headers={"If-Match": ok.headers["etag"]})
        assert bad.status_code == 422 and bad.json()["error"] == "invalid_config"
        assert bad.json()["errors"][0]["loc"] == "system.timezone"

        history = (await web.get("/api/v1/config/history")).json()["versions"]
        assert history[0]["current"] is True and len(history) >= 2
        assert (await web.get("/api/v1/config/schema")).json()["title"] == "ConfigDoc"

    async with running.web_client(role="viewer") as viewer:
        assert (await viewer.get("/api/v1/config")).status_code == 403


async def test_device_config_carries_the_posix_rule_and_its_own_entry(running):
    async with running.device_client() as dev:
        got = await dev.get("/api/v1/device/config")
        assert got.status_code == 200
        body = got.json()
        assert body["system"]["timezone"] == "Australia/Brisbane"
        assert body["system"]["tz_posix"] == "AEST-10"
        assert body["device"]["screen"]["sleep"] == "23:00-06:30"
        assert "webapp" not in body and "retention" not in body["system"]
        assert (await dev.get("/api/v1/device/config", headers={"If-None-Match": got.headers["etag"]})).status_code == 304

        # The rule follows the zone.
        running.hub.config.patch({"system": {"timezone": "Australia/Sydney"}}, if_match=None, actor="test")
        assert (await dev.get("/api/v1/device/config")).json()["system"]["tz_posix"] == "AEST-10AEDT,M10.1.0,M4.1.0/3"


def test_the_doorbell_live_limit_defaults_to_60_s_and_stays_within_15_to_300(tmp_path):
    store = make_store(tmp_path)
    assert store.doc.system.live.doorbell_s == 60
    assert read_json(store.path)["system"]["live"]["doorbell_s"] == 60
    for bad in (14, 301, "soon"):
        with pytest.raises(ConfigInvalid) as caught:
            store.patch({"system": {"live": {"doorbell_s": bad}}}, if_match=None, actor="test")
        assert any(err["loc"] == "system.live.doorbell_s" for err in caught.value.errors), caught.value.errors
    for good in (15, 300):
        store.patch({"system": {"live": {"doorbell_s": good}}}, if_match=None, actor="test")
        assert store.doc.system.live.doorbell_s == good
    assert store.doc.system.live.cap_s == 300  # the general cap is untouched
    # A document written before the key existed loads with the default.
    hand_edit(store, lambda d: d["system"]["live"].pop("doorbell_s"))
    assert store.check_disk() == "accepted"
    assert store.doc.system.live.doorbell_s == 60


async def test_every_role_reads_the_doorbell_limit_on_me_and_the_display_on_its_config(running):
    running.trust_proxy()
    async with running.web_client(role="viewer") as viewer, running.device_client() as dev:
        assert (await viewer.get("/api/v1/config")).status_code == 403
        assert (await viewer.get("/api/v1/me")).json()["live_doorbell_s"] == 60
        live = (await dev.get("/api/v1/device/config")).json()["system"]["live"]
        assert live["doorbell_s"] == 60 and live["cap_s"] == 300
        assert all(len(key) < 24 for key in live)  # the display's JSON reader keeps keys under 24 characters

        running.hub.config.patch({"system": {"live": {"doorbell_s": 45}}}, if_match=None, actor="test")
        assert (await viewer.get("/api/v1/me")).json()["live_doorbell_s"] == 45
        assert (await dev.get("/api/v1/device/config")).json()["system"]["live"]["doorbell_s"] == 45


async def test_device_may_patch_its_entry_and_shared_settings_but_nothing_else(running):
    async with running.device_client() as dev:
        etag = (await dev.get("/api/v1/device/config")).headers["etag"]
        ok = await dev.patch("/api/v1/device/config", json={"device": {"screen": {"wake_on_motion": True}}, "system": {"card": {"keep_days": 14}}},
                             headers={"If-Match": etag})
        assert ok.status_code == 200
        assert running.hub.config.doc.esp_devices[DEVICE_ID].screen.wake_on_motion is True
        assert running.hub.config.doc.system.card.keep_days == 14

        again = await dev.patch("/api/v1/device/config", json={"device": {"name": "Hall"}}, headers={"If-Match": etag})
        assert again.status_code == 412

        etag = ok.headers["etag"]
        for body in ({"system": {"retention": {"detection_days": 1}}}, {"system": {"alert_targets": []}}):
            refused = await dev.patch("/api/v1/device/config", json=body, headers={"If-Match": etag})
            assert refused.status_code == 422 and refused.json()["error"] == "not_editable"
        webapp = await dev.patch("/api/v1/device/config", json={"webapp": {"trusted_proxies": ["0.0.0.0/0"]}}, headers={"If-Match": etag})
        assert webapp.status_code == 400
        assert running.hub.config.doc.webapp.trusted_proxies == []


async def test_a_rejected_hand_edit_reaches_the_event_log_and_the_system_page(running):
    running.trust_proxy()
    store = running.hub.config
    good = store.etag
    hand_edit(store, lambda d: d["webapp"].update(default_role="superuser"))
    for _ in range(50):  # the watcher polls every 0.1 s in tests
        if store.rejection is not None:
            break
        await __import__("asyncio").sleep(0.05)
    assert store.rejection is not None and store.etag == good
    async with running.web_client() as web:
        system = (await web.get("/api/v1/system")).json()
        assert system["config"]["rejection"]["errors"][0]["loc"] == "webapp.default_role"
        events = (await web.get("/api/v1/events", params={"kind": "system"})).json()["events"]
        assert any(e["code"] == "config_rejected" for e in events)
