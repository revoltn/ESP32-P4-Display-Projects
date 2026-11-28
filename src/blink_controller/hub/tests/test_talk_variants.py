"""Talk uplink variants (talk.py): each one's bytes against the layout in its table row.

No FFmpeg and no relay here; test_talk.py drives the variants end to end through the hub.
"""

from __future__ import annotations

import logging

import pytest

from blink_hub import talk

# One ADTS frame as FFmpeg writes it for 16 kHz mono AAC-LC: the first field log's header
# (fff160402edffc, 374 bytes) with a 3-byte body and the length fixed to 10.
ADTS = bytes([0xFF, 0xF1, 0x60, 0x40, 0x01, 0x5F, 0xFC]) + b"\x21\x10\x05"
ADTS_CRC = bytes([0xFF, 0xF0, 0x60, 0x40, 0x01, 0x9F, 0xFC, 0xAB, 0xCD]) + b"\x21\x10\x05"


def test_every_relay_message_is_type_sequence_length_payload():
    assert talk.immis_message(0x05, 1, b"ab") == bytes([0x05, 0, 0, 0, 1, 0, 0, 0, 2]) + b"ab"
    assert talk.immis_message(0x05, 2**32 + 7) == bytes([0x05, 0, 0, 0, 7, 0, 0, 0, 0])  # wraps like the relay counter


def test_the_default_is_pts90k_and_pr1303_is_still_there_unchanged():
    # pts90k was heard at the Blink Video Doorbell on 2026-11-28.
    assert talk.DEFAULT_VARIANT == "pts90k" and talk.VARIANTS["pts90k"].sequence == "pts90k"
    assert talk.talk_args("ffmpeg") == [
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+nobuffer", "-f", "s16le", "-ar", "16000", "-ac", "1", "-i", "pipe:0",
        "-c:a", "aac", "-profile:a", "aac_low", "-aac_pns", "0", "-b:a", "40k", "-ar", "16000", "-ac", "1",
        "-flush_packets", "1", "-f", "adts", "pipe:1",
    ]
    assert talk.VARIANTS["pr1303"].sequence == "relay"
    assert talk.talk_args("ffmpeg", talk.VARIANTS["pr1303"]) == [
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin",
        "-fflags", "+nobuffer", "-f", "s16le", "-ar", "16000", "-ac", "1", "-i", "pipe:0",
        "-c:a", "aac", "-profile:a", "aac_low", "-b:a", "32k", "-ar", "16000", "-ac", "1",
        "-flush_packets", "1", "-f", "adts", "pipe:1",
    ]
    assert talk.VARIANTS["pr1303"].answer_wait_s == talk.CONFIG_WAIT_S and talk.VARIANTS["pts90k"].answer_wait_s == 1.0


@pytest.mark.parametrize("name, bitrate, pns", [
    ("pr1303", "32k", True), ("nopns", "32k", False), ("pts90k", "40k", False), ("pts90k_stats", "40k", False),
    ("count0", "32k", False), ("pts90k_raw", "40k", False), ("pts90k_cfg", "40k", False),
])
def test_encoder_bitrate_and_pns(name, bitrate, pns):
    args = talk.talk_args("ffmpeg", talk.VARIANTS[name])
    assert args[args.index("-b:a") + 1] == bitrate
    assert ("-aac_pns" not in args) is pns
    if not pns:
        assert args[args.index("-aac_pns") + 1] == "0" and args.index("-aac_pns") > args.index("-c:a")


def test_pts90k_numbers_audio_with_a_90_khz_clock_from_zero():
    v = talk.VARIANTS["pts90k"]
    assert talk.PTS_PER_FRAME == 5760  # 1024 samples at 16 kHz on a 90 kHz clock
    assert v.message(0, ADTS) == bytes([0x05, 0, 0, 0, 0, 0, 0, 0, 10]) + ADTS
    assert v.message(1, ADTS)[:9] == bytes([0x05, 0, 0, 0x16, 0x80, 0, 0, 0, 10])
    assert v.message(2, ADTS)[1:5] == (11520).to_bytes(4, "big")
    assert talk.VARIANTS["pts90k_stats"].message(3, ADTS) == v.message(3, ADTS)
    assert talk.VARIANTS["pts90k_cfg"].message(3, ADTS) == v.message(3, ADTS)


def test_count0_numbers_audio_0_1_2():
    v = talk.VARIANTS["count0"]
    assert [v.message(i, ADTS)[:9] for i in range(3)] == [bytes([0x05, 0, 0, 0, i, 0, 0, 0, 10]) for i in range(3)]


def test_pts90k_raw_sends_the_access_unit_without_its_adts_header():
    v = talk.VARIANTS["pts90k_raw"]
    assert v.message(1, ADTS) == bytes([0x05, 0, 0, 0x16, 0x80, 0, 0, 0, 3]) + b"\x21\x10\x05"
    assert v.message(0, ADTS_CRC) == bytes([0x05, 0, 0, 0, 0, 0, 0, 0, 3]) + b"\x21\x10\x05"  # 9-byte header with CRC


def test_the_extra_messages():
    assert talk.LATENCY_STATS == bytes([0x12, 0x00, 0x00, 0x03, 0xE8, 0x00, 0x00, 0x00, 0x18]) + bytes(24)
    assert talk.CONFIG_REPLY == bytes([0x0C, 0xA0, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00])
    assert [n for n, v in talk.VARIANTS.items() if v.latency_stats] == ["pts90k_stats"]
    assert [n for n, v in talk.VARIANTS.items() if v.config_reply] == ["pts90k_cfg"]


def test_the_environment_picks_the_default_and_a_bad_name_falls_back(monkeypatch, caplog):
    monkeypatch.delenv(talk.VARIANT_ENV, raising=False)
    assert talk.env_variant().name == "pts90k"
    monkeypatch.setenv(talk.VARIANT_ENV, " pr1303 ")
    assert talk.env_variant().name == "pr1303"
    monkeypatch.setenv(talk.VARIANT_ENV, "loud")
    with caplog.at_level(logging.WARNING, logger="blink_hub.talk"):
        assert talk.env_variant().name == "pts90k"
    assert "is not a talk variant" in caplog.text


def test_the_module_table_lists_every_variant():
    doc = talk.__doc__ or ""
    for name in talk.VARIANTS:
        assert f"| {name}" in doc, name
