"""The report built from hand-made result records: the H1 shape, per camera type."""

from __future__ import annotations

from h1_blink.report import build_report


def home(backend: str, *, missing_bell=("battery_voltage",)) -> dict:
    return {
        "schema": 1, "when_utc": "2026-11-21T01:00:00Z", "step": "home", "backend": backend,
        "ok": True, "endpoint": "GET /api/v4/accounts/<id>/homescreen", "requests": [{}],
        "devices": [
            {"alias": "cam-1", "kind": "camera", "type": "catalina", "present": ["name"],
             "missing": ["firmware"]},
            {"alias": "cam-2", "kind": "camera", "type": "catalina", "present": ["name"],
             "missing": []},
            {"alias": "bell-1", "kind": "doorbell", "type": "lotus", "present": ["name"],
             "missing": list(missing_bell)},
        ],
    }


def live(backend: str, alias: str, *, playable: bool | None, size: int = 1000,
         outcome: str = "completed", first: float = 6.5) -> dict:
    return {
        "schema": 1, "when_utc": "2026-11-21T01:05:00Z", "step": "live", "backend": backend,
        "camera": {"alias": alias}, "ok": bool(playable), "outcome": outcome,
        "playable": playable, "live": {"bytes": size, "t_first_byte_s": first},
    }


def snapshot(backend: str, alias: str, ok: bool = True) -> dict:
    return {
        "schema": 1, "when_utc": "2026-11-21T01:03:00Z", "step": "snapshot",
        "backend": backend, "camera": {"alias": alias}, "ok": ok,
        "outcome": "new_image" if ok else "reference_unchanged", "timings": {"total_s": 9.25},
    }


def section(report: str, title: str) -> str:
    start = report.index(title)
    end = report.find("\n## ", start + 1)
    return report[start:end if end > 0 else None]


def test_a_type_passes_when_any_camera_of_it_played():
    records = [
        home("madmachinations"),
        live("madmachinations", "cam-1", playable=False, outcome="stalled"),
        live("madmachinations", "cam-2", playable=True, first=7.0),
        live("madmachinations", "bell-1", playable=True, first=11.0),
        snapshot("madmachinations", "cam-1"),
    ]
    summary = section(build_report(records), "## 0.")
    assert ("| camera / catalina | cam-1, cam-2 | madmachinations | cam-1 NO (stalled); "
            "cam-2 yes | 6.5 to 7.0 s | cam-1 9.2 s | firmware |") in summary
    assert "| doorbell / lotus | bell-1 | madmachinations | yes | 11.0 s | not run | battery_voltage |" in summary
    assert "**madmachinations**: yes, every camera type" in summary
    assert "**blinkpy**: incomplete" in summary
    assert "| camera / catalina | cam-1, cam-2 | blinkpy | cam-1 not run; cam-2 not run |" in summary


def test_a_type_with_no_playable_stream_fails_the_client():
    records = [
        home("blinkpy"),
        live("blinkpy", "cam-1", playable=True),
        live("blinkpy", "cam-2", playable=True),
        live("blinkpy", "bell-1", playable=None, size=0, outcome="no_video"),
    ]
    summary = section(build_report(records), "## 0.")
    assert "| doorbell / lotus | bell-1 | blinkpy | NO (no_video) |" in summary
    assert "**blinkpy**: NO, at least one camera type" in summary


def test_an_unchecked_recording_is_not_counted_as_playable():
    records = [home("blinkpy"), live("blinkpy", "bell-1", playable=None)]
    summary = section(build_report(records), "## 0.")
    assert "bytes, not checked" in summary and "**blinkpy**: incomplete" in summary


def test_the_newest_record_wins_and_attempts_are_counted():
    records = [
        home("blinkpy"),
        live("blinkpy", "cam-1", playable=False, outcome="no_video", size=0),
        {**live("blinkpy", "cam-1", playable=True), "when_utc": "2026-11-21T02:00:00Z"},
    ]
    report = build_report(records)
    assert "cam-1 yes" in section(report, "## 0.")
    assert "| blinkpy | cam-1 | completed | yes |" in section(report, "## 5.")
    assert section(report, "## 5.").count("| 2 |") == 1  # two attempts on record


def test_owner_section_lists_every_alias_for_the_model_names():
    report = build_report([home("madmachinations")])
    owner = section(report, "## 10.")
    for row in ("| cam-1 | camera / catalina | |", "| bell-1 | doorbell / lotus | |"):
        assert row in owner
    assert "rewrites this file" in owner


def test_an_empty_report_still_has_every_section():
    report = build_report([])
    for number in range(11):
        assert f"## {number}." in report
    assert "(no home-screen read yet)" in report
