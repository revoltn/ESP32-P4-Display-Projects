"""The supervised live view (5.6) with each library's relay client against a fake relay."""

from __future__ import annotations

import asyncio

import fake_blink
import pytest
from conftest import synthetic_transport_stream
from helpers import BACKENDS, make_backend, route_relay

from h1_blink import probe, rules
from h1_blink.interface import CapRefused, SpikeError
from h1_blink.ledger import Ledger
from h1_blink.live import run_live

both = pytest.mark.parametrize("name", BACKENDS)


async def setup_live(name, http, store, fake, monkeypatch, relay, authority, tmp_path, **relay_options):
    relay_options.setdefault("payload", synthetic_transport_stream(40))
    server = await relay(**relay_options)
    if name == "madmachinations":
        route_relay(monkeypatch, server, authority)
        fake.relay_url = server.url(by_name=True)
    else:
        fake.relay_url = server.url()
    access = make_backend(name, http, store, fake, monkeypatch)
    home = await access.home()
    ledger = Ledger(tmp_path / "state" / "live_ledger.json")
    return access, home.cameras[0], ledger, server


@both
async def test_live_records_then_stops_closes_and_marks_done(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        repeat=True, interval_s=0.02,
    )
    out = tmp_path / "out" / "live.ts"

    result = await run_live(access, camera, seconds=1, out_file=out, ledger=ledger)

    assert result.outcome == "completed" and not result.failed
    assert result.bytes > 0 and out.stat().st_size == result.bytes
    assert result.t_first_byte_s is not None and result.t_first_byte_s < 5
    assert 0.8 <= result.t_streaming_s <= 2.0
    assert out.read_bytes()[0] == 0x47
    # What the relay saw: the real token, the serial from its own address, then STOP.
    seen = server.auth_fields()
    assert seen["token"] == fake_blink.LIVEVIEW_TOKEN
    assert seen["serial"] == "G8T1TEST00000001" and seen["connection"] == "CONNTEST00001"
    assert seen["client_id"] == 4242
    assert result.stop_sent and server.frame_types()[-1] == 0x07
    assert 0x0A in server.frame_types()  # keep-alive
    assert result.command_done == "ok" and fake.count("POST", "/done") == 1
    assert fake.count("POST", "/liveview") == 1 and server.connections == 1
    assert result.tls_verified is (name == "madmachinations")
    assert result.serial_matches_home is True
    # A clean session leaves no cooldown behind and releases the sync module.
    ledger.check_live(camera.key, camera.network_id)


@both
async def test_empty_token_mode_sends_zero_bytes(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        close_when_sent=True,
    )
    result = await run_live(
        access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger, token_mode="empty"
    )
    assert server.auth_fields()["token"] == ""
    assert result.token_mode == "empty" and result.bytes > 0
    assert result.outcome == "relay_closed_early" and not result.failed


@both
async def test_failure_is_not_retried_and_starts_the_cooldown(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        require_token=True,
    )
    result = await run_live(
        access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger, token_mode="empty"
    )
    assert result.failed and result.outcome == "relay_closed_before_video"
    assert result.bytes == 0 and not (tmp_path / "x.ts").exists()
    assert server.connections == 1 and fake.count("POST", "/liveview") == 1  # no second try
    assert result.command_done == "ok"

    with pytest.raises(CapRefused) as refused:
        await run_live(access, camera, seconds=5, out_file=tmp_path / "y.ts", ledger=ledger)
    assert 100 < refused.value.wait_s <= rules.LIVE_FAIL_COOLDOWN_S
    assert fake.count("POST", "/liveview") == 1  # refused before anything was sent


@both
async def test_no_video_in_time_is_a_failure_with_clean_teardown(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    monkeypatch.setattr(rules, "LIVE_FIRST_VIDEO_TIMEOUT_S", 0.3)
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path, payload=b"",
    )
    result = await run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    assert result.failed and result.outcome == "no_video"
    assert result.stop_sent and 0x07 in server.frame_types()
    assert fake.count("POST", "/done") == 1 and server.connections == 1


@both
async def test_stall_is_a_failure(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    monkeypatch.setattr(rules, "LIVE_STALL_TIMEOUT_S", 0.3)
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
    )  # sends 40 packets once, then stays silent
    result = await run_live(access, camera, seconds=30, out_file=tmp_path / "x.ts", ledger=ledger)
    assert result.failed and result.outcome == "stalled" and result.bytes > 0
    with pytest.raises(CapRefused):
        ledger.check_live(camera.key, camera.network_id)


@both
async def test_session_ended_by_blink_is_noticed_through_the_command_poll(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    monkeypatch.setattr(rules, "LIVE_POLL_MIN_S", 0.05)
    fake.liveview_extra = {"polling_interval": 0.05}
    fake.live_command_ends_after_polls = 2
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        repeat=True, interval_s=0.02,
    )
    result = await run_live(access, camera, seconds=20, out_file=tmp_path / "x.ts", ledger=ledger)
    assert result.outcome == "ended_by_blink" and not result.failed
    assert result.ended_by_blink and result.polls == 2
    assert result.t_total_s < 10


async def test_blinkpy_patch_recovers_payloads_that_split_packets(
    http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    payload = synthetic_transport_stream(60)
    access, camera, ledger, server = await setup_live(
        "blinkpy", http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        payload=payload, frame_bytes=1000, close_when_sent=True,
    )
    out = tmp_path / "x.ts"
    result = await run_live(access, camera, seconds=5, out_file=out, ledger=ledger)
    data = out.read_bytes()
    # Released blinkpy keeps only payloads that start with 0x47: 2 of these 12.
    assert len(data) % 188 == 0 and data == payload
    assert all(data[i] == 0x47 for i in range(0, len(data), 188))
    assert result.relay_diagnostics["resync_skipped_bytes"] == 0
    assert result.relay_diagnostics["frame_types"]["0x00"] == 12


async def test_madmachinations_relay_stops_at_a_payload_that_splits_a_packet(
    http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        "madmachinations", http, store, fake, monkeypatch, relay, certificate_authority,
        tmp_path, payload=synthetic_transport_stream(60), frame_bytes=1000,
    )
    result = await run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    # The library as shipped: the first payload is passed on, the second is fatal.
    assert result.outcome == "relay_closed_early" and result.bytes == 1000
    assert "framing" in result.reason


async def test_madmachinations_relay_needs_the_start_frame(
    http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        "madmachinations", http, store, fake, monkeypatch, relay, certificate_authority,
        tmp_path, send_start=False,
    )
    result = await run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    assert result.failed and result.outcome == "relay_closed_before_video"
    assert "before authentication" in result.reason


async def test_madmachinations_relay_refuses_an_unknown_certificate(
    http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    server = await relay(payload=synthetic_transport_stream(10))
    route_relay(monkeypatch, server, certificate_authority, trusted=False)  # pinned file only
    fake.relay_url = server.url(by_name=True)
    access = make_backend("madmachinations", http, store, fake, monkeypatch)
    camera = (await access.home()).cameras[0]
    ledger = Ledger(tmp_path / "state" / "live_ledger.json")
    result = await run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    assert result.failed and result.outcome == "relay_connect_failed"
    assert "certificate" in result.reason
    assert server.auth_headers == []  # the token never left
    assert result.command_done == "ok"


@both
async def test_ctrl_c_ends_the_session_cleanly_and_keeps_the_result(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        repeat=True, interval_s=0.02,
    )
    out = tmp_path / "live.ts"
    task = asyncio.create_task(run_live(access, camera, seconds=60, out_file=out, ledger=ledger))
    for _ in range(200):  # until some video has been written
        await asyncio.sleep(0.02)
        if out.exists() and out.stat().st_size > 0:
            break
    task.cancel()  # what asyncio.run does on the first Ctrl+C
    result = await task

    assert result.outcome == "interrupted" and not result.failed
    assert result.bytes > 0 and result.file == out.name and result.t_streaming_s is not None
    assert result.stop_sent and server.frame_types()[-1] == 0x07
    assert result.command_done == "ok" and fake.count("POST", "/done") == 1
    ledger.check_live(camera.key, camera.network_id)  # no cooldown after a clean stop
    assert fake.count("POST", "/liveview") == 1


@both
async def test_ctrl_c_before_any_video_counts_as_a_failure(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path
):
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        payload=b"",
    )
    task = asyncio.create_task(
        run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    )
    for _ in range(100):  # until the relay has the auth header
        await asyncio.sleep(0.02)
        if server.auth_headers:
            break
    task.cancel()
    result = await task
    assert result.outcome == "interrupted" and result.failed
    assert result.command_done == "ok" and not (tmp_path / "x.ts").exists()
    with pytest.raises(CapRefused):
        ledger.check_live(camera.key, camera.network_id)


@both
async def test_other_transports_are_reported_not_attempted(
    name, http, store, fake, monkeypatch, tmp_path
):
    fake.relay_url = "rtsps://127.0.0.1:443/live/abc"
    access = make_backend(name, http, store, fake, monkeypatch)
    camera = (await access.home()).cameras[0]
    ledger = Ledger(tmp_path / "state" / "live_ledger.json")
    result = await run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    assert result.failed and result.outcome == "unsupported_transport"
    assert result.transport == "rtsps" and fake.count("POST", "/done") == 1


@both
async def test_caps_refuse_before_any_request(name, http, store, fake, monkeypatch, tmp_path):
    access = make_backend(name, http, store, fake, monkeypatch)
    camera = (await access.home()).cameras[0]
    ledger = Ledger(tmp_path / "state" / "live_ledger.json")
    with pytest.raises(SpikeError, match="between 1 and 300"):
        await run_live(access, camera, seconds=301, out_file=tmp_path / "x.ts", ledger=ledger)
    ledger.begin_live("another-camera", camera.network_id, 60)  # someone else is live
    with pytest.raises(CapRefused, match="one at a time"):
        await run_live(access, camera, seconds=5, out_file=tmp_path / "x.ts", ledger=ledger)
    assert fake.count("POST", "/liveview") == 0


@both
async def test_recorded_stream_is_judged_playable_by_ffprobe(
    name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
    real_transport_stream,
):
    access, camera, ledger, server = await setup_live(
        name, http, store, fake, monkeypatch, relay, certificate_authority, tmp_path,
        payload=real_transport_stream, close_when_sent=True,
    )
    out = tmp_path / "live.ts"
    result = await run_live(access, camera, seconds=10, out_file=out, ledger=ledger)
    assert result.bytes == len(real_transport_stream)
    report = probe.probe(out)
    assert report["playable"] is True
    video = next(s for s in report["streams"] if s["type"] == "video")
    audio = next(s for s in report["streams"] if s["type"] == "audio")
    assert (video["codec"], video["width"], video["height"]) == ("h264", 320, 180)
    assert (audio["codec"], audio["sample_rate"], audio["channels"]) == ("aac", 16000, 1)
    assert report["decoded_frames"] and report["decoded_frames"] > 30


def test_probe_says_no_for_a_file_that_is_not_video(tmp_path):
    junk = tmp_path / "junk.ts"
    junk.write_bytes(b"this is not a transport stream" * 100)
    report = probe.probe(junk)
    if not report["ffprobe_found"]:
        pytest.skip("ffprobe is not installed")
    assert report["playable"] is False
