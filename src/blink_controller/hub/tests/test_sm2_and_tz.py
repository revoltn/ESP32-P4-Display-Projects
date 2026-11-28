"""Path parsing for both Sync Module layouts, and the POSIX rule the displays are given."""

from datetime import datetime, timezone

import pytest

from blink_hub import sm2, tzrule


def test_layout_a_parses_with_time_from_the_path_as_utc():
    clip = sm2.parse("blink/26-04/26-04-28/04-38-40_garage_001.mp4")
    assert clip.layout == "A"
    assert clip.start_utc == datetime(2026, 4, 28, 4, 38, 40, tzinfo=timezone.utc)
    assert (clip.camera_raw, clip.camera, clip.seq, clip.backup) == ("garage", "garage", "001", False)


def test_layout_b_parses_with_day_in_the_file_name():
    clip = sm2.parse("blink/26-10/28-07-15-30_BackYard_1234567.mp4")
    assert clip.layout == "B"
    assert clip.start_utc == datetime(2026, 10, 28, 7, 15, 30, tzinfo=timezone.utc)
    assert (clip.camera_raw, clip.seq) == ("BackYard", "1234567")


def test_camera_names_may_contain_underscores():
    assert sm2.parse("blink/26-04/26-04-28/04-38-40_front_door_cam_012.mp4").camera_raw == "front_door_cam"
    assert sm2.parse("blink/26-04/28-04-38-40_front_door_77.mp4").camera_raw == "front_door"


def test_windows_separators_and_upper_case_extension_are_accepted():
    clip = sm2.parse("blink\\26-04\\26-04-28\\04-38-40_garage_001.MP4")
    assert clip.rel_path == "blink/26-04/26-04-28/04-38-40_garage_001.MP4"


def test_backup_folder_is_flagged():
    assert sm2.parse("blink_backup/26-04/26-04-28/04-38-40_garage_001.mp4").backup is True


BRISBANE = tzrule.get_zone("Australia/Brisbane")


def test_backup_names_read_in_local_time():
    # A real name from the first daily backup (2026-11-21): it appeared at 18:00 AEST (08:00 UTC),
    # so 16:45 must be local time, i.e. 06:45 UTC.
    clip = sm2.parse("blink_backup/26-11/26-11-21/16-45-46_front_276.mp4", backup_zone=BRISBANE)
    assert clip.start_utc == datetime(2026, 11, 21, 6, 45, 46, tzinfo=timezone.utc)
    assert clip.start_utc.tzinfo == timezone.utc


def test_each_root_uses_its_own_zone():
    a = "blink/26-11/26-11-21/16-45-46_front_1.mp4"
    b = "blink_backup/26-11/26-11-21/16-45-46_front_1.mp4"
    assert sm2.parse(a, backup_zone=BRISBANE).start_utc == datetime(2026, 11, 21, 16, 45, 46, tzinfo=timezone.utc)
    assert sm2.parse(b, clip_zone=BRISBANE).start_utc == datetime(2026, 11, 21, 16, 45, 46, tzinfo=timezone.utc)
    assert sm2.parse(a, clip_zone=BRISBANE).start_utc == datetime(2026, 11, 21, 6, 45, 46, tzinfo=timezone.utc)


def test_local_time_across_midnight_and_month_end():
    # 05:00 local on the 1st of the month is 19:00 UTC on the last day of the previous month.
    clip = sm2.parse("blink_backup/26-12/26-12-01/05-00-00_door_9.mp4", backup_zone=BRISBANE)
    assert clip.start_utc == datetime(2026, 11, 30, 19, 0, 0, tzinfo=timezone.utc)


@pytest.mark.parametrize(
    "path, reason",
    [
        ("blink/.tmp/8f3a2b1c.mp4", "in_progress"),
        ("blink/26-04/.tmp/04-38-40_garage_001.mp4", "in_progress"),
        ("dcim/26-04/26-04-28/04-38-40_garage_001.mp4", "not_under_blink"),
        ("blink/26-04/26-05-28/04-38-40_garage_001.mp4", "layout"),  # day folder of another month
        ("blink/26-04/26-04-28/garage.mp4", "layout"),
        ("blink/26-04/26-04-28/04-38-40_garage_001.mov", "layout"),
        ("blink/26-13/26-13-01/04-38-40_garage_001.mp4", "bad_time"),
        ("blink/26-04/26-04-28/25-00-00_garage_001.mp4", "bad_time"),
        ("blink/26-04/26-04-28/extra/04-38-40_garage_001.mp4", "layout"),
        ("blink/../etc/passwd", "bad_path"),
        ("", "bad_path"),
    ],
)
def test_paths_that_are_not_clips_are_refused_with_a_reason(path, reason):
    with pytest.raises(sm2.PathRejected) as caught:
        sm2.parse(path)
    assert caught.value.reason == reason


def test_camera_ids_are_share_safe_and_names_match_loosely():
    assert sm2.camera_id_for("Back_Yard") == "back_yard"
    assert sm2.camera_id_for("Front Door!") == "front_door"
    assert sm2.camera_id_for("CON") == "cam_con"  # a name Windows refuses for a folder
    assert sm2.camera_id_for("...") == "camera"
    assert sm2.match_key("Back Yard") == sm2.match_key("BackYard") == sm2.match_key("back_yard")


def test_brisbane_has_no_daylight_saving_rule():
    assert tzrule.posix_tz("Australia/Brisbane") == "AEST-10"


def test_zones_with_daylight_saving_carry_the_rule():
    assert tzrule.posix_tz("Australia/Sydney") == "AEST-10AEDT,M10.1.0,M4.1.0/3"
    assert tzrule.posix_tz("UTC") == "UTC0"


def test_unknown_zone_is_refused():
    assert not tzrule.is_valid_zone("Australia/Atlantis")
    assert not tzrule.is_valid_zone("../etc/passwd")
    with pytest.raises(Exception):
        tzrule.posix_tz("Australia/Atlantis")
