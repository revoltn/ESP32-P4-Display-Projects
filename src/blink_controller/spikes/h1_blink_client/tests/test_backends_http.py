"""Both backends against the fake Blink server: the same expectations for each."""

from __future__ import annotations

import json
from urllib.parse import parse_qs, urlsplit

import fake_blink
import pytest
from helpers import BACKENDS, callback_for, make_backend

from h1_blink import fsperm
from h1_blink.interface import (
    AutomaticLoginForbidden,
    ForbiddenRequest,
    NeedsLogin,
    NotInThisSpike,
    SpikeError,
    VerificationNeeded,
)

pytestmark = pytest.mark.parametrize("name", BACKENDS)


# ------------------------------------------------------------------------ home
async def test_home_is_one_read_and_finds_every_device(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()

    assert len(fake.requests) == 1
    assert fake.requests[0]["method"] == "GET"
    assert fake.requests[0]["path"].endswith(f"/accounts/{fake_blink.ACCOUNT}/homescreen")
    assert [c.kind for c in home.cameras] == ["camera", "camera", "camera", "doorbell"]
    assert [c.type for c in home.cameras] == ["sedona", "catalina", "sedona", "lotus"]
    assert home.networks[0].armed is True
    assert home.sync_modules[0].fields["local_storage_status"] == "active"
    doorbell = home.cameras[-1]
    assert doorbell.fields["firmware"] == "12.80"
    assert doorbell.fields["battery_state"] == "ok"
    # The contract's camera row has no firmware or voltage; the report must say so.
    assert home.cameras[0].fields["firmware"] is None
    assert home.cameras[0].fields["battery_voltage"] is None
    assert set(home.library_view) == {c.key for c in home.cameras}


async def test_home_uses_the_endpoint_version_of_its_library(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    await access.home()
    version = "v3" if name == "blinkpy" else "v4"
    assert fake.requests[0]["path"].startswith(f"/api/{version}/")


# ------------------------------------------------------------- snapshot (B12)
async def test_snapshot_waits_until_the_thumbnail_reference_changes(
    name, http, store, fake, monkeypatch
):
    fake.rereads_until_new_thumbnail = 3
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    camera = home.cameras[0]
    before = len(fake.requests)

    result = await access.snapshot(camera)

    assert result.ok and result.outcome == "new_image"
    assert result.reference_changed and result.rereads == 3
    assert result.image == fake_blink.JPEG
    assert result.command_id_present
    assert fake.count("POST", "/thumbnail") == 1
    reads = [r for r in fake.requests[before:] if r["path"].endswith("/homescreen")]
    assert len(reads) == 3
    # Two waits of 2 s between the three re-reads, none after the last.
    assert access.slept.count(2.0) == 2


async def test_snapshot_does_not_pass_off_an_unchanged_reference(
    name, http, store, fake, monkeypatch
):
    fake.rereads_until_new_thumbnail = 0  # the reference never changes
    access = make_backend(name, http, store, fake, monkeypatch)
    camera = (await access.home()).cameras[0]
    before = len(fake.requests)

    result = await access.snapshot(camera)

    assert not result.ok and result.outcome == "reference_unchanged"
    assert result.rereads == 6
    reads = [r for r in fake.requests[before:] if r["path"].endswith("/homescreen")]
    assert len(reads) == 6
    assert access.slept.count(2.0) == 5
    assert fake.count("POST", "/thumbnail") == 1  # never asked twice


async def test_snapshot_command_is_not_replayed_after_a_server_error(
    name, http, store, fake, monkeypatch
):
    fake.fail_once.append(("POST", "/thumbnail", 503))
    access = make_backend(name, http, store, fake, monkeypatch)
    camera = (await access.home()).cameras[-1]
    with pytest.raises(SpikeError, match="503"):
        await access.snapshot(camera)
    assert fake.count("POST", "/thumbnail") == 1


async def test_snapshot_refuses_an_offline_camera_without_sending(
    name, http, store, fake, monkeypatch
):
    fake.homescreen["cameras"][0]["status"] = "offline"
    access = make_backend(name, http, store, fake, monkeypatch)
    camera = (await access.home()).cameras[0]
    with pytest.raises(SpikeError, match="offline"):
        await access.snapshot(camera)
    assert fake.count("POST", "/thumbnail") == 0


async def test_snapshot_paths_differ_by_device_kind(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    await access.snapshot(home.cameras[-1])  # the doorbell
    post = next(r for r in fake.requests if r["method"] == "POST")
    assert post["path"] == (
        f"/api/v1/accounts/{fake_blink.ACCOUNT}/networks/{fake_blink.NETWORK}"
        f"/doorbells/{fake_blink.DOORBELL}/thumbnail"
    )


# -------------------------------------------------- tokens (B3, B4) and B5
async def test_expired_token_is_refreshed_once_and_saved(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch, expires_in=-10)
    await access.home()

    assert len(fake.token_calls) == 1
    form = fake.token_calls[0]
    assert form["grant_type"] == "refresh_token" and form["refresh_token"] == "refresh-0"
    assert "password" not in form and "username" not in form
    saved = json.loads(store(name).path.read_text())
    assert saved["refresh_token"] == "refresh-1"  # B4: the rotated token is on disk
    assert access.session_summary()["token_file_saves_this_run"] >= 1
    assert fsperm.owner_only(store(name).path)[0]


async def test_rejected_session_is_refreshed_once_then_retried(
    name, http, store, fake, monkeypatch
):
    fake.valid_access = {"somebody-else"}  # our saved access token is no longer valid
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    assert len(home.cameras) == 4
    assert len(fake.token_calls) == 1
    assert fake.count("GET", "/homescreen") == 2  # refused once, then accepted


async def test_refused_refresh_never_becomes_a_sign_in(name, http, store, fake, monkeypatch):
    fake.token_status = 400
    access = make_backend(name, http, store, fake, monkeypatch, expires_in=-10)

    with pytest.raises(NeedsLogin):
        await access.home()

    assert len(fake.token_calls) == 1  # one refresh attempt, not a loop
    assert all(call["grant_type"] == "refresh_token" for call in fake.token_calls)
    assert not [p for p in fake.paths() if "/oauth/v2/" in p]
    assert fake.count("GET", "/homescreen") == 0
    # The refused refresh token is still on disk; nothing was thrown away.
    assert json.loads(store(name).path.read_text())["refresh_token"] == "refresh-0"


async def test_no_session_means_no_request_at_all(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch, session=False)
    with pytest.raises(NeedsLogin):
        await access.home()
    with pytest.raises(NeedsLogin):
        await access.refresh()
    assert fake.requests == []


async def test_explicit_refresh_rotates_and_saves(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    await access.refresh()
    assert len(fake.token_calls) == 1
    assert json.loads(store(name).path.read_text())["refresh_token"] == "refresh-1"


# --------------------------------------------------------------- sign-in (B1)
async def test_hosted_sign_in_exchanges_once_and_stores_no_password(
    name, http, store, fake, monkeypatch
):
    access = make_backend(name, http, store, fake, monkeypatch, session=False)
    url = access.login_start()
    assert fake.requests == []  # building the address is local
    query = parse_qs(urlsplit(url).query)
    assert urlsplit(url).path == "/oauth/v2/authorize"
    if name == "blinkpy":  # the other library's sign-in host is redirected by the fixture
        assert urlsplit(url).netloc == "api.oauth.blink.com"
    assert query["client_id"] == ["android"] and query["code_challenge_method"] == ["S256"]
    redirect, state = access.login_expected_state()
    assert redirect == "https://applinks.blink.com/signin/callback"
    assert query["state"] == [state]

    await access.login_complete(callback_for(url, redirect))

    assert len(fake.token_calls) == 1
    form = fake.token_calls[0]
    assert form["grant_type"] == "authorization_code" and form["code"] == "auth-code-1"
    assert form["client_id"] == "android" and form["code_verifier"]
    assert "password" not in form and "username" not in form
    text = store(name).path.read_text()
    saved = json.loads(text)
    assert "password" not in text.lower() and "username" not in text.lower()
    assert saved["refresh_token"] == "refresh-1"
    assert str(saved["account_id"]) == str(fake_blink.ACCOUNT)
    assert fsperm.owner_only(store(name).path)[0]
    assert access.session_summary()["signed_in"] is True
    assert access.session_summary()["region"] == "prsg"


async def test_a_wrong_callback_spends_the_sign_in_without_any_request(
    name, http, store, fake, monkeypatch
):
    access = make_backend(name, http, store, fake, monkeypatch, session=False)
    url = access.login_start()
    redirect, _ = access.login_expected_state()
    with pytest.raises(SpikeError):
        await access.login_complete(callback_for(url, redirect, state="not-the-state"))
    assert fake.requests == []
    # The sign-in is spent: even the right callback is refused now.
    with pytest.raises(SpikeError):
        await access.login_complete(callback_for(url, redirect))
    assert fake.requests == []


async def test_refused_code_is_reported_and_not_retried(name, http, store, fake, monkeypatch):
    fake.token_status = 400
    access = make_backend(name, http, store, fake, monkeypatch, session=False)
    url = access.login_start()
    redirect, _ = access.login_expected_state()
    with pytest.raises(NeedsLogin):
        await access.login_complete(callback_for(url, redirect))
    assert len(fake.token_calls) == 1
    assert access.session_summary()["signed_in"] is False


async def test_region_lookup_moves_on_only_after_406(name, http, store, fake, monkeypatch):
    fake.tier_statuses = [406, 406]
    access = make_backend(name, http, store, fake, monkeypatch, session=False)
    url = access.login_start()
    redirect, _ = access.login_expected_state()
    await access.login_complete(callback_for(url, redirect))
    assert fake.count("GET", "/users/tier_info") == 3
    assert access.session_summary()["region"] == "prsg"


async def test_pin_verification_is_one_send_and_one_check(name, http, store, fake, monkeypatch):
    fake.verification = {"client": True}
    access = make_backend(name, http, store, fake, monkeypatch, session=False)
    url = access.login_start()
    redirect, _ = access.login_expected_state()
    with pytest.raises(VerificationNeeded) as needed:
        await access.login_complete(callback_for(url, redirect))
    assert needed.value.kind == "client"
    assert fake.pins_sent == 0  # nothing is sent until a person agrees
    assert json.loads(store(name).path.read_text())["refresh_token"] == "refresh-1"

    await access.verification_send("client")
    assert fake.pins_sent == 1
    with pytest.raises(SpikeError):
        await access.verification_submit("client", "000000")
    await access.verification_submit("client", "123456")
    await access.verification_check()
    assert fake.pins_sent == 1
    assert fake.count("POST", "/pin/verify") == 2


# ----------------------------------------------------------- live-view commands
async def test_live_start_returns_a_ticket_and_keeps_the_secrets_out_of_repr(
    name, http, store, fake, monkeypatch
):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    ticket = await access.live_start(home.cameras[0])

    assert ticket.scheme == "immis" and ticket.token == fake_blink.LIVEVIEW_TOKEN
    assert ticket.serial_in_url == "G8T1TEST00000001"
    assert ticket.command_id == 987654321 and ticket.duration_s == 300
    assert fake_blink.LIVEVIEW_TOKEN not in repr(ticket) and "immis://" not in repr(ticket)
    post = [r for r in fake.requests if r["method"] == "POST"]
    assert len(post) == 1
    assert post[0]["path"].startswith("/api/v6/") and post[0]["path"].endswith("/liveview")
    assert json.loads(post[0]["body"]) == {"intent": "liveview", "motion_event_start_time": None}

    status = await access.command_status(ticket.network_id, ticket.command_id)
    assert not status.failed and not status.ended
    await access.command_done(ticket.network_id, ticket.command_id)
    assert fake.count("POST", "/done") == 1


async def test_doorbell_live_view_uses_the_v2_path(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    await access.live_start(home.cameras[-1])
    post = next(r for r in fake.requests if r["method"] == "POST")
    assert post["path"] == (
        f"/api/v2/accounts/{fake_blink.ACCOUNT}/networks/{fake_blink.NETWORK}"
        f"/doorbells/{fake_blink.DOORBELL}/liveview"
    )


async def test_busy_live_view_request_fails_once(name, http, store, fake, monkeypatch):
    fake.liveview_status = 409
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    with pytest.raises(SpikeError, match="409"):
        await access.live_start(home.cameras[0])
    assert fake.count("POST", "/liveview") == 1


async def test_only_the_plain_live_view_intent_exists_in_this_spike(
    name, http, store, fake, monkeypatch
):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    with pytest.raises(NotInThisSpike):
        await access.live_start(home.cameras[0], "extended_liveview")
    assert fake.count("POST", "/liveview") == 0


# -------------------------------------------------------------- storage (H3)
async def test_storage_status_is_one_get(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    before = len(fake.requests)
    status = await access.storage_status(home.sync_modules[0])
    assert status["usb_state"] == "mounted" and status["usb_storage_full"] is False
    made = fake.requests[before:]
    assert [r["method"] for r in made] == ["GET"]
    assert made[0]["path"] == (
        f"/api/v1/accounts/{fake_blink.ACCOUNT}/networks/{fake_blink.NETWORK}"
        f"/sync_modules/{fake_blink.SYNC_MODULE}/local_storage/status"
    )


@pytest.mark.parametrize("leaf", ["eject", "mount"])
async def test_storage_eject_and_mount_are_single_posts(
    name, leaf, http, store, fake, monkeypatch
):
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    call = access.storage_eject if leaf == "eject" else access.storage_mount
    ref = await call(home.sync_modules[0])
    assert ref is not None and ref.network_id == fake_blink.NETWORK
    assert fake.count("POST", f"/local_storage/{leaf}") == 1


# ------------------------------------------------- declared, not implemented
async def test_later_spikes_are_declared_but_not_written(name, http, store, fake, monkeypatch):
    access = make_backend(name, http, store, fake, monkeypatch)
    with pytest.raises(NotInThisSpike):
        await access.arm(fake_blink.NETWORK, True)
    with pytest.raises(NotInThisSpike):
        await access.push_register("anything")
    assert fake.requests == []


# ------------------------------------------------------- transport-level guard
@pytest.mark.parametrize(
    "method,path",
    [
        ("POST", "/oauth/v2/signin"),
        ("GET", "/oauth/v2/authorize"),
        ("POST", "/oauth/v2/2fa/verify"),
        ("POST", "/clients/720202/update"),
        ("POST", "/api/v1/accounts/1/networks/2/sync_modules/3/local_storage/format"),
        ("POST", "/api/v1/accounts/1/networks/2/sync_modules/3/local_storage/manifest/request"),
        ("DELETE", "/api/v1/accounts/1/networks/2/sync_modules/3/local_storage"),
    ],
)
async def test_requests_this_spike_must_never_send_are_stopped(
    name, method, path, http, store, fake, monkeypatch
):
    session, log = http
    with pytest.raises(ForbiddenRequest):
        await session.request(method, fake.root + path)
    assert fake.requests == []
    assert log.refused


async def test_requests_to_other_hosts_are_stopped(name, http, store, fake, monkeypatch):
    session, _ = http
    with pytest.raises(ForbiddenRequest):
        await session.get("https://example.invalid/thumbnail.jpg")


async def test_library_start_up_cannot_sign_in(name, http, store, fake, monkeypatch):
    if name != "blinkpy":
        pytest.skip("only blinkpy has a start-up that signs in by itself")
    access = make_backend(name, http, store, fake, monkeypatch, expires_in=-10)
    with pytest.raises(AutomaticLoginForbidden):
        await access._blink.start()
    with pytest.raises(AutomaticLoginForbidden):
        await access._auth.refresh_tokens(refresh=False)
    assert fake.requests == []
