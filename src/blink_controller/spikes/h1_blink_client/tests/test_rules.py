"""The rules in interface.BlinkAccess, without any HTTP: a scripted backend and a fake clock."""

from __future__ import annotations

import pytest

from h1_blink import rules
from h1_blink.interface import (
    BlinkAccess,
    CommandFailed,
    CommandRef,
    CommandTimeout,
    NotInThisSpike,
    SpikeError,
    read_command_status,
)
from h1_blink.model import Camera, parse_home

JPEG = b"\xff\xd8\xff\xe0picture"


class Scripted(BlinkAccess):
    """A backend whose answers are lists; time only moves when it sleeps."""

    name = "scripted"
    library = "none"

    def __init__(self, *, thumbnails, statuses=None, command_id=77, images=None) -> None:
        super().__init__()
        self.now = 1000.0
        self.sleeps: list[float] = []
        self.calls: list[str] = []
        self.thumbnails = list(thumbnails)  # one per home() read, the last repeats
        self.statuses = list(statuses or [{"complete": True}])
        self.command_id = command_id
        self.images = list(images) if images is not None else None
        self._clock = lambda: self.now
        self._sleep = self._fake_sleep
        self.gate = rules.CommandGate(clock=self._clock, sleep=self._fake_sleep)

    async def _fake_sleep(self, seconds: float) -> None:
        self.sleeps.append(seconds)
        self.now += seconds

    def camera(self, thumbnail="/thumb?ts=1", status="done") -> Camera:
        return Camera(id=5, network_id=9, kind="camera", name="C", thumbnail=thumbnail,
                      online=status != "offline")

    async def home(self):
        self.calls.append("home")
        thumbnail = self.thumbnails.pop(0) if len(self.thumbnails) > 1 else self.thumbnails[0]
        return parse_home(
            {"cameras": [{"id": 5, "network_id": 9, "name": "C", "thumbnail": thumbnail}]}
        )

    async def _snapshot_request(self, camera):
        self.calls.append("request")
        return CommandRef(9, self.command_id) if self.command_id else None

    async def _thumbnail_bytes(self, camera):
        self.calls.append(f"download {camera.thumbnail}")
        if self.images is None:
            return JPEG
        return self.images.pop(0) if len(self.images) > 1 else self.images[0]

    async def _command_status_raw(self, network_id, command_id):
        self.calls.append("status")
        return self.statuses.pop(0) if len(self.statuses) > 1 else self.statuses[0]

    async def _command_done(self, network_id, command_id):
        self.calls.append("done")

    async def _live_start(self, camera):
        self.calls.append("live")
        raise SpikeError("not scripted")

    async def _storage_get(self, module, leaf):
        return {}

    async def _storage_post(self, module, leaf):
        self.calls.append(f"storage {leaf}")
        return {"id": 5}

    def open_relay(self, ticket, camera, token_mode):
        raise NotImplementedError

    def login_start(self):
        return ""

    async def login_complete(self, callback_url):
        return None

    def login_expected_state(self):
        return "", ""

    async def refresh(self):
        return None

    def session_summary(self):
        return {}

    async def close(self):
        return None


# -------------------------------------------------------------- snapshot (B12)
async def test_snapshot_stops_at_the_first_changed_reference():
    access = Scripted(thumbnails=["/thumb?ts=1", "/thumb?ts=1", "/thumb?ts=2"])
    result = await access.snapshot(access.camera())
    assert result.ok and result.rereads == 3 and result.reference_changed
    assert access.calls == ["request", "status", "home", "home", "home", "download /thumb?ts=2"]
    assert access.sleeps == [2.0, 2.0]
    assert result.t_reference_s == pytest.approx(4.0) and result.t_total_s == pytest.approx(4.0)


async def test_snapshot_gives_up_after_six_rereads_two_seconds_apart():
    access = Scripted(thumbnails=["/thumb?ts=1"])
    result = await access.snapshot(access.camera())
    assert not result.ok and result.outcome == "reference_unchanged"
    assert result.rereads == rules.SNAPSHOT_REREADS == 6
    assert access.calls.count("home") == 6 and access.calls.count("request") == 1
    assert access.sleeps == [rules.SNAPSHOT_REREAD_GAP_S] * 5  # none after the last read
    assert result.t_total_s == pytest.approx(10.0)
    # The picture Blink still has is fetched once for inspection, and not called new.
    assert access.calls[-1] == "download /thumb?ts=1" and result.image == JPEG


async def test_snapshot_without_a_command_id_still_needs_a_changed_reference():
    access = Scripted(thumbnails=["/thumb?ts=1", "/thumb?ts=2"], command_id=None)
    result = await access.snapshot(access.camera())
    assert result.ok and not result.command_id_present
    assert "status" not in access.calls
    assert result.rereads == 2


async def test_a_completed_command_alone_is_not_a_new_picture():
    """Stricter than madmachinations' capture_snapshot, which accepts this."""
    access = Scripted(thumbnails=["/thumb?ts=1"], command_id=77)
    result = await access.snapshot(access.camera())
    assert not result.ok and result.command_id_present and not result.reference_changed


async def test_changed_reference_with_a_bad_download_keeps_trying_within_the_six():
    access = Scripted(
        thumbnails=["/thumb?ts=2"], images=[None, b"<html>not yet</html>", JPEG]
    )
    result = await access.snapshot(access.camera())
    assert result.ok and result.rereads == 3
    assert result.t_reference_s == pytest.approx(0.0)  # changed at the first re-read


async def test_changed_reference_that_never_downloads_is_its_own_outcome():
    access = Scripted(thumbnails=["/thumb?ts=2"], images=[b"not a jpeg"])
    result = await access.snapshot(access.camera())
    assert not result.ok and result.outcome == "image_unavailable"
    assert result.reference_changed and result.rereads == 6 and result.image is None


async def test_offline_camera_gets_no_command():
    access = Scripted(thumbnails=["/x"])
    with pytest.raises(SpikeError, match="offline"):
        await access.snapshot(access.camera(status="offline"))
    with pytest.raises(SpikeError, match="offline"):
        await access.live_start(access.camera(status="offline"))
    assert access.calls == []


# ------------------------------------------------------- command polling (B9)
async def test_command_wait_polls_every_second_until_complete():
    access = Scripted(thumbnails=["/x"], statuses=[{"complete": False}] * 3 + [{"complete": True}])
    await access.wait_command(CommandRef(9, 77))
    assert access.calls == ["status"] * 4 and access.sleeps == [1.0, 1.0, 1.0]


async def test_command_wait_gives_up_at_ninety_seconds():
    access = Scripted(thumbnails=["/x"], statuses=[{"complete": False}])
    with pytest.raises(CommandTimeout):
        await access.wait_command(CommandRef(9, 77))
    assert sum(access.sleeps) == rules.COMMAND_POLL_CAP_S == 90.0
    assert set(access.sleeps) == {rules.COMMAND_POLL_STEP_S}


async def test_failed_command_ends_the_wait_and_the_snapshot_without_rereads():
    access = Scripted(thumbnails=["/x"], statuses=[{"complete": False, "status": "failed"}])
    with pytest.raises(CommandFailed):
        await access.snapshot(access.camera())
    assert "home" not in access.calls and access.calls.count("request") == 1


@pytest.mark.parametrize(
    "raw,style,expected",
    [
        ({"complete": True}, "app", (True, False, True)),
        ({"complete": False, "status": 0, "status_code": 908}, "app", (False, False, False)),
        ({"complete": False, "status": "failed"}, "app", (False, True, True)),
        # blinkpy's fixture: healthy and still running.
        ({"status_code": 908, "commands": [{"id": 7, "state_condition": "running"}]},
         "legacy", (False, False, False)),
        ({"status_code": 908, "commands": [{"id": 7, "state_condition": "done"}]},
         "legacy", (False, False, True)),
        ({"status_code": 908, "commands": [{"id": 8, "state_condition": "done"}]},
         "legacy", (False, False, False)),  # somebody else's child command
        ({"complete": True, "status_code": 908}, "legacy", (True, False, True)),
        ({"status_code": 307, "message": "busy"}, "legacy", (False, True, True)),
        ({"message": "no status code at all"}, "legacy", (False, True, True)),
        (None, "app", (False, True, True)),
    ],
)
def test_command_status_is_read_the_way_each_library_reads_it(raw, style, expected):
    status = read_command_status(raw, 7, style=style)
    assert (status.complete, status.failed, status.ended) == expected


# ------------------------------------------------------------ command gate (B7)
async def test_commands_are_serialised_and_at_least_300_ms_apart():
    access = Scripted(thumbnails=["/x"])
    async with access.gate.slot():
        access.now += 0.05  # the command itself took 50 ms
    async with access.gate.slot():
        pass
    assert access.sleeps == [pytest.approx(0.3)]  # measured from the end of the first
    access.now += 5
    async with access.gate.slot():
        pass
    assert len(access.sleeps) == 1 and access.gate.commands == 3


async def test_every_command_goes_through_the_gate():
    access = Scripted(thumbnails=["/thumb?ts=1", "/thumb?ts=2"])
    await access.snapshot(access.camera())
    await access.command_done(9, 77)
    module = parse_home({"sync_modules": [{"id": 3, "network_id": 9}]}).sync_modules[0]
    await access.storage_eject(module)
    await access.storage_mount(module)
    with pytest.raises(SpikeError):
        await access.live_start(access.camera())
    assert access.gate.commands == 5
    assert await access.storage_status(module) == {}  # a read: not a command
    assert access.gate.commands == 5


# ------------------------------------------------------- declared, not written
async def test_what_belongs_to_later_spikes_raises_and_sends_nothing():
    access = Scripted(thumbnails=["/x"])
    with pytest.raises(NotInThisSpike, match="M2"):
        await access.arm(9, True)
    with pytest.raises(NotInThisSpike, match="H4"):
        await access.push_register("key")
    with pytest.raises(NotInThisSpike):
        await access.live_start(access.camera(), "extended_liveview")
    with pytest.raises(NotInThisSpike):
        await access.verification_send("client")
    assert access.calls == [] and access.gate.commands == 0
    assert not hasattr(access, "storage_format")
    assert not hasattr(access, "talk_start")


def test_the_constants_are_the_design_values():
    assert (rules.COMMAND_MIN_GAP_S, rules.COMMAND_POLL_CAP_S) == (0.3, 90.0)
    assert (rules.SNAPSHOT_REREADS, rules.SNAPSHOT_REREAD_GAP_S) == (6, 2.0)
    assert (rules.LIVE_MAX_SECONDS, rules.LIVE_REST_AFTER_CAP_S) == (300, 60.0)
    assert (rules.LIVE_FAIL_COOLDOWN_S, rules.LIVE_OPENS_PER_HOUR) == (120.0, 40)
    assert (rules.LIVE_FIRST_VIDEO_TIMEOUT_S, rules.LIVE_STALL_TIMEOUT_S) == (30.0, 25.0)
    assert (rules.LIVE_STOP_WAIT_S, rules.LIVE_SESSIONS_PER_SYNC_MODULE) == (0.3, 1)
    assert rules.IMMIS_STOP_FRAME == bytes([7, 0, 0, 0, 1, 0, 0, 0, 0])
