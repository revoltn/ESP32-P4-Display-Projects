"""Clip ingest: exactly one complete copy of each clip on the share, whatever is interrupted."""

from __future__ import annotations

import asyncio
import time
from datetime import datetime, timedelta, timezone
from zoneinfo import ZoneInfo

import pytest

from blink_hub.hub import Hub
from blink_hub.ingest import part_name
from blink_hub.server import HubServers

from conftest import DEVICE_ID, VOLUME, Running, sha256_of
from display_protocol import ConnectionCut, crc32_bytes, crc32_file, read_from, upload_clip
from sim_display import Faults, chunks_of, damaged_body

BRISBANE = ZoneInfo("Australia/Brisbane")


def utc_of(clip) -> datetime:
    return datetime.strptime(clip["utc"], "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc)


def expected_rel(clip, camera_id: str, suffix: str = "") -> str:
    local = utc_of(clip).astimezone(BRISBANE)
    return f"clips/{camera_id}/{local:%Y/%m/%d}/{camera_id}_{local:%Y-%m-%d_%H-%M-%S}{suffix}.mp4"


async def put_raw(running: Running, clip, data: bytes, *, offset: int = 0, crc: str | None = None, size: int | None = None, volume: str = VOLUME):
    async with running.device_client() as dev:
        return await dev.put(
            f"/api/v1/clips/{clip['path']}", params={"offset": offset}, content=data,
            headers={"Upload-Length": str(size if size is not None else clip["size"]),
                     "X-Clip-Crc32": crc or clip["crc32"], "X-Volume": volume},
        )


# ---- the whole card ------------------------------------------------------------------------------------


async def test_every_clip_from_a_fake_card_lands_exactly_once(running, card):
    summary = await running.sim(card)
    expected = len(card.uploads)
    assert expected == 10
    assert (summary.ready, summary.filed, summary.failed, summary.held) == (expected, expected, 0, 0)
    assert set(summary.not_ready.values()) >= {"too_small"}  # the small and the truncated file never leave the card
    assert len(summary.not_ready) == 2

    files = running.clip_files()
    assert len(files) == expected
    assert sorted(sha256_of(f) for f in files) == sorted(sha256_of(card.file(c["path"])) for c in card.uploads)
    assert running.part_files() == []
    db = running.hub.db
    assert db.scalar("SELECT COUNT(*) FROM clips WHERE state='complete'") == expected
    assert db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'") == expected
    assert {r["id"] for r in db.all("SELECT id FROM cameras")} == {"front", "back_yard", "side", "doorbell"}

    # A second pass (a display reboot) finds nothing to do and changes nothing.
    again = await running.sim(card, reset_reason="sw_reset")
    assert (again.held_before, again.filed, again.bytes_sent) == (expected, 0, 0)
    assert running.clip_files() == files
    assert db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'") == expected


async def test_a_clip_at_1430_utc_files_under_the_next_day_in_brisbane(running, card):
    clip, outcome = await running.upload(card, "14-30-00_Side_001")
    assert outcome.result == "filed"
    utc = utc_of(clip)
    assert (utc.hour, utc.minute) == (14, 30)
    next_day = (utc + timedelta(days=1)).date()
    rel = outcome.answer.body["path"]
    assert rel == f"clips/side/{next_day:%Y/%m/%d}/side_{next_day:%Y-%m-%d}_00-30-00.mp4"
    assert (running.share / rel).is_file()

    # A zone on the other side of the date line files the same instant under the same UTC date.
    running.hub.config.patch({"system": {"timezone": "America/Los_Angeles"}}, if_match=None, actor="test")
    other, outcome = await running.upload(card, "14-30-00_Front_001")
    local = utc_of(other).astimezone(ZoneInfo("America/Los_Angeles"))
    assert outcome.answer.body["path"] == f"clips/front/{local:%Y/%m/%d}/front_{local:%Y-%m-%d_%H-%M-%S}.mp4"
    assert local.date() == utc.date()


async def test_both_layouts_are_filed_with_the_time_from_the_path(running, card):
    a, out_a = await running.upload(card, "21-05-10_Back_Yard_001")  # layout A, underscore in the name
    b, out_b = await running.upload(card, "23-59-58_Side_")  # layout B: blink/YY-MM/DD-HH-MM-SS_<name>_<id>.mp4
    assert (a["layout"], b["layout"]) == ("A", "B")
    assert out_a.answer.body["path"] == expected_rel(a, "back_yard")
    assert out_b.answer.body["path"] == expected_rel(b, "side")
    rows = {r["layout"]: r for r in running.hub.db.all("SELECT * FROM clips")}
    assert rows["A"]["start_utc"] == utc_of(a).timestamp() and rows["A"]["camera_raw"] == "Back_Yard"
    assert rows["B"]["start_utc"] == utc_of(b).timestamp() and rows["B"]["seq"] == "100103"
    assert rows["A"]["codec"] == "h264" and rows["A"]["has_audio"] == 1 and rows["A"]["duration_s"] == pytest.approx(3.0, abs=0.3)


async def test_two_clips_in_the_same_second_get_stable_names_in_any_order(running, card):
    second, out2 = await running.upload(card, "14-30-00_Front_002")  # the later sequence arrives first
    first, out1 = await running.upload(card, "14-30-00_Front_001")
    assert out1.answer.body["path"] == expected_rel(first, "front")
    assert out2.answer.body["path"] == expected_rel(second, "front", "_2")


# ---- interruption and resume -----------------------------------------------------------------------------


async def test_an_interrupted_upload_resumes_from_the_offset(running, card):
    clip = card.find("00-10-05_Doorbell_001")
    source = card.file(clip["path"])
    link = running.link()
    cut_at = 200_000

    def cut(total: int) -> None:
        if total >= cut_at:
            raise ConnectionCut("test: cable pulled")

    with pytest.raises(ConnectionCut):
        await asyncio.to_thread(link.put, VOLUME, clip["path"], clip["size"], clip["crc32"], 0, read_from(source, 0), on_sent=cut)

    # The hub kept what arrived; nothing is on the share yet.
    for _ in range(100):
        state = await asyncio.to_thread(link.head, VOLUME, clip["path"], clip["size"])
        if state is not None and state.offset > 0:
            break
        await asyncio.sleep(0.05)
    assert state is not None and not state.complete
    assert 0 < state.offset <= cut_at + 8192 and state.length == clip["size"]
    assert running.clip_files() == []
    query = await asyncio.to_thread(link.query, VOLUME, [(clip["path"], clip["size"])])
    assert query.partial == {clip["path"]: state.offset} and query.missing == []

    # Sending from the wrong place is refused with the right place.
    wrong = await put_raw(running, clip, b"x" * 10, offset=5)
    assert wrong.status_code == 409 and int(wrong.headers["upload-offset"]) == state.offset
    assert wrong.json()["offset"] == state.offset

    # Only the rest is sent.
    rest = source.read_bytes()[state.offset:]
    done = await put_raw(running, clip, rest, offset=state.offset)
    assert done.status_code == 201
    files = running.clip_files()
    assert len(files) == 1 and sha256_of(files[0]) == sha256_of(source)
    assert running.part_files() == []


async def test_the_simulator_survives_a_cut_connection_on_every_clip(running, card):
    summary = await running.sim(card, faults=Faults(cut_after=150_000, cut_clips=99))
    expected = len(card.uploads)
    assert summary.connections_cut == expected and summary.resumes >= expected
    assert (summary.filed, summary.failed) == (expected, 0)
    assert all(clip["resumed_from"] and clip["resumed_from"][0] > 0 for clip in summary.clips)
    files = running.clip_files()
    assert len(files) == expected
    assert sorted(sha256_of(f) for f in files) == sorted(sha256_of(card.file(c["path"])) for c in card.uploads)
    assert summary.bytes_sent < 1.6 * sum(c["size"] for c in card.uploads)  # resumed, not restarted


async def test_a_partial_upload_survives_a_hub_restart(tmp_path, settings, card):
    clip = card.find("03-15-20_Front_001")
    data = card.file(clip["path"]).read_bytes()
    half = len(data) // 2

    servers = HubServers(Hub(settings))
    await servers.start()
    first = Running(hub=servers.hub, servers=servers, tmp_path=tmp_path)
    got = await put_raw(first, clip, data[:half])  # a body shorter than Upload-Length
    assert got.status_code == 202 and int(got.headers["upload-offset"]) == half
    await servers.stop()

    servers = HubServers(Hub(settings))
    await servers.start()
    second = Running(hub=servers.hub, servers=servers, tmp_path=tmp_path)
    try:
        state = await asyncio.to_thread(second.link().head, VOLUME, clip["path"], clip["size"])
        assert state.offset == half and not state.complete
        done = await put_raw(second, clip, data[half:], offset=half)
        assert done.status_code == 201
        assert [sha256_of(f) for f in second.clip_files()] == [sha256_of(card.file(clip["path"]))]
    finally:
        await servers.stop()


async def test_a_newer_request_takes_over_from_a_stalled_one(running, card):
    """The display's Wi-Fi dropped without a FIN: the hub still waits on the old socket."""
    clip = card.find("08-00-00_Doorbell_001")
    data = card.file(clip["path"]).read_bytes()
    stalled = asyncio.Event()

    async def stalling_body():
        yield data[:100_000]
        stalled.set()
        await asyncio.sleep(3600)  # never finishes, never disconnects

    old = asyncio.create_task(running.hub.ingest.receive(
        device_id=DEVICE_ID, volume=VOLUME, path=clip["path"], size=clip["size"], crc32=clip["crc32"], offset=0,
        stream=stalling_body(),
    ))
    await stalled.wait()
    await asyncio.sleep(0.05)

    # The display reconnects: HEAD shows the bytes that arrived, and a new PUT finishes the clip.
    state = await asyncio.to_thread(running.link().head, VOLUME, clip["path"], clip["size"])
    assert state.offset == 100_000
    done = await put_raw(running, clip, data[100_000:], offset=100_000)
    assert done.status_code == 201
    superseded = await asyncio.wait_for(old, 5)
    assert superseded.status == 409 and superseded.body["error"] == "superseded"
    assert [sha256_of(f) for f in running.clip_files()] == [sha256_of(card.file(clip["path"]))]


# ---- idempotence -----------------------------------------------------------------------------------------


async def test_uploading_a_held_clip_again_changes_nothing(running, card):
    clip, outcome = await running.upload(card, "03-15-20_Front_001")
    assert outcome.result == "filed"
    files = running.clip_files()
    stamp = files[0].stat().st_mtime_ns
    events = running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'")

    for _ in range(2):
        again = await put_raw(running, clip, card.file(clip["path"]).read_bytes())
        assert again.status_code == 200 and again.json()["status"] == "held"
    _, outcome = await running.upload(card, "03-15-20_Front_001")
    assert outcome.result == "held"
    head = await asyncio.to_thread(running.link().head, VOLUME, clip["path"], clip["size"])
    assert head.complete and head.offset == clip["size"]

    assert running.clip_files() == files and files[0].stat().st_mtime_ns == stamp
    assert running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'") == events == 1
    assert running.part_files() == []


async def test_the_same_bytes_from_another_volume_are_not_filed_twice(running, card):
    clip, _ = await running.upload(card, "03-15-20_Front_001")
    copy = await put_raw(running, clip, card.file(clip["path"]).read_bytes(), volume="OTHER-CARD")
    assert copy.status_code == 200 and copy.json()["duplicate"] is True
    assert len(running.clip_files()) == 1
    assert running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'") == 1
    query = await asyncio.to_thread(running.link().query, "OTHER-CARD", [(clip["path"], clip["size"])])
    assert query.missing == [] and query.partial == {}


async def test_a_file_already_on_the_share_is_adopted_when_the_ledger_is_lost(running, card):
    """The private volume was wiped; the share still holds the clip. No second copy appears."""
    clip, _ = await running.upload(card, "03-15-20_Front_001")
    db = running.hub.db
    db.execute("DELETE FROM events")
    db.execute("DELETE FROM clips")
    _, outcome = await running.upload(card, "03-15-20_Front_001")
    assert outcome.result == "filed"
    assert len(running.clip_files()) == 1
    assert outcome.answer.body["path"] == expected_rel(clip, "front")


# ---- checks ----------------------------------------------------------------------------------------------


async def test_a_clip_damaged_in_transit_gets_422_and_is_accepted_on_resend(running, card):
    clip = card.find("00-20-30_Back_Yard_001")
    good = card.file(clip["path"]).read_bytes()
    damaged, _ = damaged_body(card.file(clip["path"]), "flip")
    assert damaged != good and len(damaged) == len(good)

    bad = await put_raw(running, clip, damaged)  # the CRC header is the true file's
    assert bad.status_code == 422
    assert bad.json()["error"] == "crc_mismatch" and bad.json()["final"] is False
    assert running.clip_files() == [] and running.part_files() == []
    query = await asyncio.to_thread(running.link().query, VOLUME, [(clip["path"], clip["size"])])
    assert query.missing == [clip["path"]]  # the display queues it again, from 0

    ok = await put_raw(running, clip, good)
    assert ok.status_code == 201
    assert [sha256_of(f) for f in running.clip_files()] == [sha256_of(card.file(clip["path"]))]


async def test_a_torn_read_fails_the_playable_check_and_is_accepted_on_resend(running, card):
    clip = card.find("00-20-30_Back_Yard_001")
    torn, torn_crc = damaged_body(card.file(clip["path"]), "torn")
    assert torn_crc == crc32_bytes(torn) != clip["crc32"]

    bad = await put_raw(running, clip, torn, crc=torn_crc)  # length and CRC are fine; it does not play
    assert bad.status_code == 422 and bad.json()["error"] == "not_playable"
    assert running.clip_files() == []

    ok = await put_raw(running, clip, card.file(clip["path"]).read_bytes())
    assert ok.status_code == 201 and len(running.clip_files()) == 1


async def test_the_simulator_resends_corrupted_clips(running, card):
    for mode in ("flip", "torn"):
        summary = await running.sim(card, faults=Faults(corrupt=2, corrupt_mode=mode), limit=2)
        assert (summary.corrupt_sent, summary.rejected_422, summary.filed, summary.failed) == (2, 2, 2, 0), mode
    assert len(running.clip_files()) == 4


async def test_a_file_that_never_plays_is_given_up_after_three_identical_tries(running, card):
    clip = card.find("00-20-30_Back_Yard_001")
    torn, torn_crc = damaged_body(card.file(clip["path"]), "torn")
    answers = [await put_raw(running, clip, torn, crc=torn_crc) for _ in range(3)]
    assert [a.status_code for a in answers] == [422, 422, 422]
    assert [a.json()["final"] for a in answers] == [False, False, True]

    query = await asyncio.to_thread(running.link().query, VOLUME, [(clip["path"], clip["size"])])
    assert query.rejected == {clip["path"]: "not_playable"} and query.missing == []
    outcome = await asyncio.to_thread(upload_clip, running.link(), VOLUME, clip["path"], card.file(clip["path"]),
                                      body=lambda off: chunks_of(torn, off), crc32=torn_crc)
    assert outcome.result == "failed"
    assert running.clip_files() == []
    assert len(list((running.share / "incoming" / "rejected").glob("*.mp4"))) == 1  # kept for a look
    assert running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE code='clip_rejected'") == 1


async def test_bad_requests_are_400_never_422(running, card):
    clip = card.find("03-15-20_Front_001")
    data = card.file(clip["path"]).read_bytes()
    async with running.device_client() as dev:
        url = f"/api/v1/clips/{clip['path']}"
        full = {"Upload-Length": str(clip["size"]), "X-Clip-Crc32": clip["crc32"], "X-Volume": VOLUME}
        for missing in full:
            headers = {k: v for k, v in full.items() if k != missing}
            assert (await dev.put(url, content=data, headers=headers)).status_code == 400, missing
        assert (await dev.put(url, content=data, headers={**full, "X-Clip-Crc32": "xyz"})).status_code == 400
        assert (await dev.put(url, content=data, headers={**full, "X-Volume": "bad volume!"})).status_code == 400
        assert (await dev.put(url, params={"offset": clip["size"] + 1}, content=b"", headers=full)).status_code == 400
        assert (await dev.put("/api/v1/clips/blink/notes.txt", content=data, headers=full)).status_code == 400
        too_long = await dev.put(url, content=data + b"extra", headers=full)
        assert too_long.status_code == 400 and too_long.json()["error"] == "body_too_long"
        huge = await dev.put(url, content=b"", headers={**full, "Upload-Length": str(600 * 1024 * 1024)})
        assert huge.status_code == 413
    assert running.clip_files() == []


async def test_query_tells_missing_partial_held_and_refused_apart(running, card):
    held, _ = await running.upload(card, "03-15-20_Front_001")
    part = card.find("08-00-00_Doorbell_001")
    await put_raw(running, part, card.file(part["path"]).read_bytes()[:70_000])
    missing = card.find("21-05-10_Back_Yard_001")
    async with running.device_client() as dev:
        got = await dev.post("/api/v1/clips/query", json={"volume": VOLUME, "clips": [
            {"path": held["path"], "size": held["size"]},
            {"path": part["path"], "size": part["size"]},
            {"path": missing["path"], "size": missing["size"]},
            {"path": held["path"], "size": held["size"] + 1},  # same path, another size: another clip
            {"path": "blink/.tmp/8f3a2b1c.mp4", "size": 150000},
            {"path": "blink_backup/26-11/26-11-19/04-00-00_Front_001.mp4", "size": 1000},
            {"path": "blink/26-11/readme.txt", "size": 10},
        ]})
        assert got.status_code == 200
        body = got.json()
        assert body["missing"] == [missing["path"], held["path"]]
        assert body["partial"] == [{"path": part["path"], "offset": 70_000}]
        assert {r["path"]: r["reason"] for r in body["rejected"]} == {
            "blink/.tmp/8f3a2b1c.mp4": "in_progress",
            "blink_backup/26-11/26-11-19/04-00-00_Front_001.mp4": "backup_folder_off",
            "blink/26-11/readme.txt": "layout",
        }
        head = await dev.head(f"/api/v1/clips/{missing['path']}", headers={"X-Volume": VOLUME})
        assert head.status_code == 404


async def test_the_same_path_at_a_new_size_replaces_the_earlier_upload(running, card):
    """The display sent a file too early (it grew afterwards). The whole file takes its place."""
    early = card.find("14-30-00_Front_002")
    whole = card.find("14-30-00_Front_001")
    early_bytes = card.file(early["path"]).read_bytes()
    whole_bytes = card.file(whole["path"]).read_bytes()
    assert len(early_bytes) != len(whole_bytes)
    path = whole["path"]
    as_early = {"path": path, "size": len(early_bytes), "crc32": crc32_bytes(early_bytes)}
    first = await put_raw(running, as_early, early_bytes)
    assert first.status_code == 201
    await running.hub.pipeline.drain(30)
    second = await put_raw(running, whole, whole_bytes)
    assert second.status_code == 200 and second.json()["status"] == "replaced"
    await running.hub.pipeline.drain(30)
    assert second.json()["event"] == first.json()["event"] and second.json()["path"] == first.json()["path"]
    assert [sha256_of(f) for f in running.clip_files()] == [sha256_of(card.file(path))]
    assert running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'") == 1


# ---- crash recovery ----------------------------------------------------------------------------------------


def _filing_row(running: Running, clip, rel_path: str) -> int:
    """Put the ledger where a crash between the intent and the completion would leave it."""
    name = part_name(VOLUME, clip["path"], clip["size"])
    utc = utc_of(clip).timestamp()
    cur = running.hub.db.execute(
        "INSERT INTO clips (volume, src_path, size, state, part_name, device_id, camera_raw, camera_id, layout, seq, start_utc, "
        "duration_s, rel_path, sha256, crc32, created_at) VALUES (?, ?, ?, 'filing', ?, ?, 'Front', 'front', 'A', '001', ?, 4.0, ?, ?, ?, ?)",
        (VOLUME, clip["path"], clip["size"], name, DEVICE_ID, utc, rel_path, "0" * 64, clip["crc32"], time.time()),
    )
    return cur.lastrowid


async def test_a_crash_between_intent_and_rename_is_finished_at_start(running, card):
    clip = card.find("03-15-20_Front_001")
    rel = expected_rel(clip, "front")
    clip_id = _filing_row(running, clip, rel)
    part = running.share / "incoming" / part_name(VOLUME, clip["path"], clip["size"])
    part.write_bytes(card.file(clip["path"]).read_bytes())

    assert running.hub.ingest.recover() == {"completed": 0, "moved": 1, "reset": 0}
    row = running.hub.db.one("SELECT * FROM clips WHERE id=?", (clip_id,))
    assert row["state"] == "complete" and row["event_id"]
    assert (running.share / rel).is_file() and not part.exists()
    again = await put_raw(running, clip, card.file(clip["path"]).read_bytes())
    assert again.status_code == 200 and len(running.clip_files()) == 1


async def test_a_crash_between_rename_and_completion_is_finished_at_start(running, card):
    clip = card.find("03-15-20_Front_001")
    rel = expected_rel(clip, "front")
    clip_id = _filing_row(running, clip, rel)
    dest = running.share / rel
    dest.parent.mkdir(parents=True)
    dest.write_bytes(card.file(clip["path"]).read_bytes())

    assert running.hub.ingest.recover() == {"completed": 1, "moved": 0, "reset": 0}
    assert running.hub.db.one("SELECT state FROM clips WHERE id=?", (clip_id,))["state"] == "complete"
    assert running.hub.db.scalar("SELECT COUNT(*) FROM events WHERE kind='motion'") == 1
    _, outcome = await running.upload(card, "03-15-20_Front_001")
    assert outcome.result == "held" and len(running.clip_files()) == 1


async def test_an_intent_with_no_file_anywhere_is_undone(running, card):
    clip = card.find("03-15-20_Front_001")
    clip_id = _filing_row(running, clip, expected_rel(clip, "front"))
    assert running.hub.ingest.recover() == {"completed": 0, "moved": 0, "reset": 1}
    assert running.hub.db.one("SELECT state FROM clips WHERE id=?", (clip_id,))["state"] == "partial"
    _, outcome = await running.upload(card, "03-15-20_Front_001")
    assert outcome.result == "filed" and len(running.clip_files()) == 1


async def test_crc_of_the_reference_client_matches_the_hub(card):
    clip = card.uploads[0]
    assert crc32_file(card.file(clip["path"])) == clip["crc32"]
