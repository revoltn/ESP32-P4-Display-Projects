"""The caps ledger (5.4, 5.6, risk 11) with a clock the test controls."""

from __future__ import annotations

import pytest

from h1_blink import fsperm, rules
from h1_blink.interface import CapRefused
from h1_blink.ledger import Ledger

CAMERA, OTHER, NETWORK = "45001_camera_600001", "45001_camera_600002", 45001


class Clock:
    def __init__(self) -> None:
        self.now = 1_800_000_000.0

    def __call__(self) -> float:
        return self.now


@pytest.fixture
def clock():
    return Clock()


@pytest.fixture
def ledger(tmp_path, clock):
    return Ledger(tmp_path / "state" / "live_ledger.json", now=clock)


def one_session(ledger, clock, camera=CAMERA, *, failed=False, hit_cap=False, seconds=5):
    ledger.begin_live(camera, NETWORK, seconds)
    clock.now += seconds
    ledger.end_live(camera, NETWORK, failed=failed, hit_cap=hit_cap)


def test_forty_opens_per_hour_per_camera(ledger, clock):
    for _ in range(rules.LIVE_OPENS_PER_HOUR):
        one_session(ledger, clock)
        clock.now += 10
    with pytest.raises(CapRefused, match="40 live views") as refused:
        ledger.check_live(CAMERA, NETWORK)
    assert 0 < refused.value.wait_s < 3600
    ledger.check_live(OTHER, NETWORK)  # the cap is per camera

    clock.now += refused.value.wait_s + 1  # the oldest open is now an hour old
    ledger.check_live(CAMERA, NETWORK)


def test_an_open_counts_even_when_it_fails(ledger, clock):
    # 39 clean sessions and a failed 40th, all inside one hour. (Forty failures
    # cannot fit in an hour: each one is followed by a 120 s cooldown.)
    for _ in range(rules.LIVE_OPENS_PER_HOUR - 1):
        one_session(ledger, clock)
        clock.now += 10
    one_session(ledger, clock, failed=True)
    clock.now += rules.LIVE_FAIL_COOLDOWN_S + 1  # the cooldown is over ...
    with pytest.raises(CapRefused, match="40 live views"):  # ... the failed open still counts
        ledger.check_live(CAMERA, NETWORK)


def test_an_open_whose_request_fails_still_counts(ledger, clock):
    """begin_live counts the open before Blink is asked; a refused request is an open."""
    ledger.begin_live(CAMERA, NETWORK, 5)
    ledger.end_live(CAMERA, NETWORK, failed=True, hit_cap=False)
    assert "cam-1: 1 live view(s) opened" in "\n".join(ledger.describe({CAMERA: "cam-1"}))


def test_failure_blocks_that_camera_for_120_seconds(ledger, clock):
    one_session(ledger, clock, failed=True)
    with pytest.raises(CapRefused, match="B25") as refused:
        ledger.check_live(CAMERA, NETWORK)
    assert refused.value.wait_s == pytest.approx(rules.LIVE_FAIL_COOLDOWN_S)
    ledger.check_live(OTHER, NETWORK)
    clock.now += 119
    with pytest.raises(CapRefused):
        ledger.begin_live(CAMERA, NETWORK, 5)
    clock.now += 2
    ledger.begin_live(CAMERA, NETWORK, 5)


def test_reaching_the_five_minute_cap_means_sixty_seconds_rest(ledger, clock):
    one_session(ledger, clock, hit_cap=True, seconds=300)
    with pytest.raises(CapRefused, match="B24") as refused:
        ledger.check_live(CAMERA, NETWORK)
    assert refused.value.wait_s == pytest.approx(rules.LIVE_REST_AFTER_CAP_S)
    clock.now += 61
    ledger.check_live(CAMERA, NETWORK)


def test_a_clean_short_session_leaves_no_cooldown(ledger, clock):
    one_session(ledger, clock)
    ledger.check_live(CAMERA, NETWORK)


def test_one_live_view_per_sync_module(ledger, clock):
    ledger.begin_live(CAMERA, NETWORK, 60)
    with pytest.raises(CapRefused, match="B19"):
        ledger.check_live(OTHER, NETWORK)
    with pytest.raises(CapRefused):
        ledger.check_snapshot(OTHER, NETWORK)  # B11: nothing else during a live view
    ledger.check_live("77001_camera_1", 77001)  # another sync module is free
    ledger.end_live(CAMERA, NETWORK, failed=False, hit_cap=False)
    ledger.check_live(OTHER, NETWORK)


def test_a_crashed_run_releases_the_sync_module_by_itself(ledger, clock):
    ledger.begin_live(CAMERA, NETWORK, 20)  # and then the process dies
    clock.now += 20 + rules.LIVE_FIRST_VIDEO_TIMEOUT_S + 31
    ledger.check_live(OTHER, NETWORK)


def test_one_snapshot_per_camera_per_minute(ledger, clock):
    ledger.begin_snapshot(CAMERA, NETWORK)
    with pytest.raises(CapRefused, match="5.4") as refused:
        ledger.begin_snapshot(CAMERA, NETWORK)
    assert refused.value.wait_s == pytest.approx(rules.SNAPSHOT_MIN_INTERVAL_S)
    ledger.begin_snapshot(OTHER, NETWORK)
    clock.now += 61
    ledger.begin_snapshot(CAMERA, NETWORK)


def test_sign_in_brake(ledger, clock):
    for _ in range(rules.LOGIN_ATTEMPTS_PER_HOUR):
        ledger.begin_login()
        clock.now += 60
    with pytest.raises(CapRefused, match="24 h"):
        ledger.begin_login()
    clock.now += 3600
    for _ in range(rules.LOGIN_ATTEMPTS_PER_DAY - rules.LOGIN_ATTEMPTS_PER_HOUR):
        ledger.begin_login()
        clock.now += 1000
    with pytest.raises(CapRefused, match="last 24 h"):
        ledger.begin_login()
    clock.now += 86400
    ledger.begin_login()


def test_the_ledger_is_shared_between_runs_and_backends(tmp_path, clock):
    path = tmp_path / "state" / "live_ledger.json"
    first = Ledger(path, now=clock)  # one run, with one backend
    one_session(first, clock, failed=True)
    second = Ledger(path, now=clock)  # a later run, with the other backend
    with pytest.raises(CapRefused):
        second.check_live(CAMERA, NETWORK)
    assert fsperm.owner_only(path)[0]


def test_describe_uses_aliases_and_never_the_keys(ledger, clock):
    one_session(ledger, clock, failed=True)
    ledger.begin_login()
    lines = ledger.describe({CAMERA: "cam-1"})
    text = "\n".join(lines)
    assert "cam-1: 1 live view(s) opened" in text and "cam-1: resting" in text
    assert "sign-in attempts in the last 24 h: 1" in text
    assert "600001" not in text and "45001" not in text


def test_a_damaged_ledger_file_is_treated_as_empty(tmp_path, clock):
    path = tmp_path / "state" / "live_ledger.json"
    path.parent.mkdir()
    path.write_text("{not json", encoding="utf-8")
    Ledger(path, now=clock).begin_live(CAMERA, NETWORK, 5)
