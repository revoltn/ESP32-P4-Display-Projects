"""The command line: parsing, and every step end to end against the fakes."""

from __future__ import annotations

import json
import shutil
import types

import fake_blink
import pytest
from conftest import synthetic_transport_stream
from helpers import BACKENDS, HARDWARE_ID, route_relay, saved_session

from h1_blink import backends, cli, rules
from h1_blink.tokenstore import TokenStore

both = pytest.mark.parametrize("name", BACKENDS)

SECRETS = [
    str(fake_blink.ACCOUNT), str(fake_blink.CLIENT), str(fake_blink.NETWORK),
    str(fake_blink.SYNC_MODULE), str(fake_blink.CAM_OUTDOOR4), str(fake_blink.CAM_OUTDOOR3),
    str(fake_blink.CAM_THIRD), str(fake_blink.DOORBELL), *fake_blink.SERIALS.values(),
    fake_blink.EMAIL, fake_blink.LIVEVIEW_TOKEN, "access-0", "access-1", "refresh-0",
    "refresh-1", "auth-code-1", HARDWARE_ID, HARDWARE_ID.lower(), "CONNTEST00001",
]
NAMES = ["Driveway", "Back Yard", "Side Gate", "Front Door", "12 Example Street", "Hallway Module"]


def assert_no_leak(text: str, *, where: str, names: bool = True) -> None:
    for secret in SECRETS + (NAMES if names else []):
        assert secret not in text, f"{secret!r} leaked into {where}"


def scan_out(out_dir) -> int:
    """Every text file the tool saved must be free of identifiers and names."""
    checked = 0
    for path in out_dir.rglob("*"):
        if path.suffix in (".json", ".md"):
            assert_no_leak(path.read_text(encoding="utf-8"), where=path.name)
            checked += 1
    return checked


def results(out_dir, step: str) -> list[dict]:
    found = []
    for path in sorted((out_dir / "results").glob("*.json")):
        record = json.loads(path.read_text(encoding="utf-8"))
        if record["step"] == step:
            found.append(record)
    return found


@pytest.fixture
def run(fake, tmp_path, monkeypatch):
    """Run one online command the way main() does, against the fake server."""
    real_create = backends.create

    def create(name, session, store, log, **options):
        options["_test_root"] = fake.root
        if backends.canonical(name) == "blinkpy":
            options["_test_token_url"] = fake.token_url
        return real_create(name, session, store, log, **options)

    monkeypatch.setattr(backends, "create", create)
    monkeypatch.setattr("h1_blink._vendor.blink_live_client.auth.OAUTH_ROOT", fake.root)
    monkeypatch.setattr(cli, "RUN_PAUSE_S", 0.0)
    state, out = tmp_path / "state", tmp_path / "out"

    async def invoke(*argv: str) -> int:
        args = cli.build_parser().parse_args(
            [*argv, "--state-dir", str(state), "--out-dir", str(out)]
        )
        return await cli.run_and_explain(args)

    invoke.state, invoke.out = state, out

    def sign_in(name: str) -> None:
        TokenStore(state / f"tokens.{name}.json").save(saved_session(name))

    invoke.sign_in = sign_in
    return invoke


# --------------------------------------------------------------------- parsing
def parse(*argv: str):
    return cli.build_parser().parse_args(list(argv))


def test_every_step_is_a_separate_command():
    assert parse("login", "-b", "blinkpy").command == "login"
    assert parse("home", "-b", "mm", "--details").details is True
    assert parse("snapshot", "cam-1", "-b", "madmachinations").camera == "cam-1"
    live = parse("live", "bell-1", "--seconds", "15", "-b", "bp")
    assert (live.camera, live.seconds, live.token) == ("bell-1", 15, "real")
    assert parse("live", "cam-1", "--seconds", "5", "--token", "empty", "-b", "mm").token == "empty"
    assert parse("storage-status", "-b", "mm").sync_module is None
    assert parse("storage-eject", "-b", "mm").confirm == ""
    assert parse("storage-mount", "-b", "mm", "--confirm", "MOUNT").confirm == "MOUNT"
    assert parse("report").command == "report"
    assert parse("status").command == "status"
    assert parse("run", "-b", "blinkpy").seconds == 20


@pytest.mark.parametrize(
    "argv",
    [
        [],  # no step
        ["home"],  # no backend
        ["home", "-b", "someone-else"],
        ["live", "cam-1", "-b", "mm"],  # --seconds is required
        ["snapshot", "-b", "mm"],  # no camera
        ["live", "cam-1", "--seconds", "5", "--token", "auto", "-b", "mm"],  # no automatic mode
        ["login", "-b", "mm", "--password", "x"],  # there is no such option
        ["storage-format", "-b", "mm"],  # there is no such command
        ["push-register", "-b", "mm"],  # there is no such command
    ],
)
def test_wrong_usage_is_rejected_by_the_parser(argv, capsys):
    with pytest.raises(SystemExit) as stopped:
        parse(*argv)
    assert stopped.value.code == 2


@pytest.mark.parametrize("seconds", ["0", "301", "-5"])
def test_live_seconds_outside_the_cap_never_start(seconds, capsys, tmp_path):
    for command in (["live", "cam-1"], ["run"]):
        with pytest.raises(SystemExit) as stopped:
            cli.main([*command, "--seconds", seconds, "-b", "mm", "--state-dir", str(tmp_path)])
        assert stopped.value.code == 2
    assert "between 1 and 300" in capsys.readouterr().err
    assert not (tmp_path / "tokens.madmachinations.json").exists()


def test_backend_aliases():
    assert backends.canonical("mm") == "madmachinations"
    assert backends.canonical("BP") == "blinkpy"
    with pytest.raises(ValueError):
        backends.canonical("other")


# ------------------------------------------------------------------------ home
@both
async def test_home_prints_devices_and_saves_only_redacted_json(name, run, fake, capsys):
    run.sign_in(name)
    assert await run("home", "-b", name) == cli.EXIT_OK
    printed = capsys.readouterr().out
    for expected in ("cam-1", "cam-2", "cam-3", "bell-1", "sm-1", "armed", "sedona",
                     "catalina", "lotus", "12.80", "4.5.11", "Driveway", "active"):
        assert expected in printed
    assert "not in the home screen: firmware, battery_voltage" in printed
    assert_no_leak(printed, where="console", names=False)

    saved = list(run.out.glob("home_*.redacted.json"))
    assert len(saved) == 1
    document = json.loads(saved[0].read_text(encoding="utf-8"))
    assert document["cameras"][0]["_h1_alias"] == "cam-1"
    assert document["cameras"][0]["type"] == "sedona"
    assert document["cameras"][0]["signals"] == {"lfr": 5, "wifi": 4, "temp": 71, "battery": 3}
    assert document["sync_modules"][0]["fw_version"] == "4.5.11"
    assert document["networks"][0]["armed"] is True
    assert scan_out(run.out) >= 2

    record = results(run.out, "home")[0]
    assert record["backend"] == name and len(record["requests"]) == 1
    doorbell = next(d for d in record["devices"] if d["alias"] == "bell-1")
    assert "firmware" in doorbell["present"] and doorbell["type"] == "lotus"
    assert fake.count("GET", "/homescreen") == 1


async def test_home_can_keep_names_when_asked(run, capsys):
    run.sign_in("madmachinations")
    await run("home", "-b", "mm", "--keep-names")
    document = json.loads(next(run.out.glob("home_*.json")).read_text(encoding="utf-8"))
    assert document["cameras"][0]["name"] == "Driveway"
    assert str(fake_blink.CAM_OUTDOOR4) not in json.dumps(document)


@both
async def test_home_details_reads_camera_records_where_the_library_can(name, run, fake, capsys):
    run.sign_in(name)
    assert await run("home", "-b", name, "--details") == cli.EXIT_OK
    printed = capsys.readouterr().out
    records = results(run.out, "camera-config")
    assert len(records) == 4
    if name == "blinkpy":
        assert fake.count("GET", "/config") == 3  # the three battery cameras
        assert "per-camera read adds: battery_voltage, firmware" in printed
        cameras = [r for r in records if r["outcome"] == "read"]
        assert len(cameras) == 3 and "battery_voltage" in cameras[0]["gained_over_home"]
    else:
        assert fake.count("GET", "/config") == 0
        assert all(r["outcome"] == "not_supported" for r in records)
    scan_out(run.out)


@both
async def test_without_a_session_nothing_is_sent_and_nobody_is_signed_in(name, run, fake, capsys):
    assert await run("home", "-b", name) == cli.EXIT_LOGIN
    printed = capsys.readouterr().out
    assert "never signs in by itself" in printed and f"login -b {name}" in printed
    assert fake.requests == []


# -------------------------------------------------------------------- snapshot
@both
async def test_snapshot_saves_the_picture_and_reports_the_time(name, run, fake, capsys):
    run.sign_in(name)
    assert await run("snapshot", "Driveway", "-b", name) == cli.EXIT_OK  # by name the first time
    printed = capsys.readouterr().out
    assert "New picture after" in printed and "re-read 2x" in printed
    pictures = list(run.out.glob("snapshot_*_cam-1_*.jpg"))
    assert len(pictures) == 1 and pictures[0].read_bytes() == fake_blink.JPEG
    record = results(run.out, "snapshot")[0]
    assert record["ok"] and record["reference_changed"] and record["rereads"] == 2
    assert record["timings"]["total_s"] >= record["timings"]["reference_changed_s"] > 0
    assert record["camera"] == {"alias": "cam-1", "kind": "camera", "type": "sedona"}

    # Within 60 s the same camera is refused from the local ledger: nothing is sent.
    before = len(fake.requests)
    assert await run("snapshot", "cam-1", "-b", name) == cli.EXIT_CAP
    assert len(fake.requests) == before
    assert "one snapshot per camera per 60 s" in capsys.readouterr().out
    scan_out(run.out)


async def test_unchanged_reference_is_a_failed_snapshot_with_the_old_picture_kept(
    run, fake, capsys, monkeypatch
):
    monkeypatch.setattr(rules, "SNAPSHOT_REREAD_GAP_S", 0.0)
    fake.rereads_until_new_thumbnail = 0
    run.sign_in("madmachinations")
    assert await run("snapshot", "bell-1", "-b", "mm") == cli.EXIT_FAILED
    printed = capsys.readouterr().out
    assert "did not change in 6 re-reads" in printed and "not a new picture" in printed
    assert len(list(run.out.glob("snapshot_*_bell-1_*_UNCHANGED.jpg"))) == 1
    record = results(run.out, "snapshot")[0]
    assert record["ok"] is False and record["outcome"] == "reference_unchanged"
    assert fake.count("POST", "/thumbnail") == 1


async def test_unknown_camera_lists_the_aliases(run, fake, capsys):
    run.sign_in("blinkpy")
    assert await run("snapshot", "garage", "-b", "blinkpy") == cli.EXIT_FAILED
    assert "cam-1, cam-2, cam-3, bell-1" in capsys.readouterr().out
    assert fake.count("POST", "/thumbnail") == 0


# ------------------------------------------------------------------------ live
async def start_relay(name, relay, fake, monkeypatch, authority, **options):
    server = await relay(**options)
    if name == "madmachinations":
        route_relay(monkeypatch, server, authority)
        fake.relay_url = server.url(by_name=True)
    else:
        fake.relay_url = server.url()
    return server


@both
async def test_live_saves_a_playable_file_and_reports_it(
    name, run, fake, capsys, monkeypatch, relay, certificate_authority, real_transport_stream
):
    await start_relay(name, relay, fake, monkeypatch, certificate_authority,
                      payload=real_transport_stream, close_when_sent=True)
    run.sign_in(name)
    assert await run("live", "cam-1", "--seconds", "10", "-b", name) == cli.EXIT_OK
    printed = capsys.readouterr().out
    assert "Time to first byte:" in printed and "Playable: yes" in printed
    assert "video h264" in printed and "audio aac 16000 Hz 1 ch" in printed
    # This relay hangs up after its last byte, so there is nobody left to send STOP to.
    assert "command done ok" in printed and "Ended: relay_closed_early" in printed
    files = list(run.out.glob(f"live_{name}_cam-1_*.ts"))
    assert len(files) == 1 and files[0].stat().st_size == len(real_transport_stream)
    record = results(run.out, "live")[0]
    assert record["ok"] and record["playable"] is True
    assert record["live"]["bytes"] == len(real_transport_stream)
    assert record["live"]["t_first_byte_s"] > 0
    assert record["live"]["ticket_fields"]["duration"] == 300
    assert "server" not in json.dumps(record) and "liveview_token" not in json.dumps(record)
    scan_out(run.out)


@both
async def test_failed_live_view_is_not_retried_and_the_camera_rests(
    name, run, fake, capsys, monkeypatch, relay, certificate_authority
):
    monkeypatch.setattr(rules, "LIVE_FIRST_VIDEO_TIMEOUT_S", 0.3)
    server = await start_relay(name, relay, fake, monkeypatch, certificate_authority, payload=b"")
    run.sign_in(name)
    assert await run("live", "cam-2", "--seconds", "5", "-b", name) == cli.EXIT_FAILED
    printed = capsys.readouterr().out
    assert "Ended: no_video" in printed and "rests for 120 s" in printed
    assert "Nothing is retried" in printed
    assert fake.count("POST", "/liveview") == 1 and server.connections == 1
    assert results(run.out, "live")[0]["ok"] is False

    # The next attempt on that camera is refused locally; with the other backend too.
    before = len(fake.requests)
    other = "blinkpy" if name == "madmachinations" else "madmachinations"
    run.sign_in(other)
    assert await run("live", "cam-2", "--seconds", "5", "-b", name) == cli.EXIT_CAP
    assert await run("live", "cam-2", "--seconds", "5", "-b", other) == cli.EXIT_CAP
    assert len(fake.requests) == before
    assert "resting" in capsys.readouterr().out


async def test_forty_opens_an_hour_is_the_limit(run, fake, capsys):
    run.sign_in("blinkpy")
    await run("home", "-b", "blinkpy")  # learn the aliases
    from h1_blink.ledger import Ledger

    key = f"{fake_blink.NETWORK}_camera_{fake_blink.CAM_OUTDOOR4}"
    ledger = Ledger(run.state / "live_ledger.json")
    for _ in range(rules.LIVE_OPENS_PER_HOUR):
        ledger.begin_live(key, fake_blink.NETWORK, 1)
        ledger.end_live(key, fake_blink.NETWORK, failed=False, hit_cap=False)
    before = len(fake.requests)
    assert await run("live", "cam-1", "--seconds", "5", "-b", "blinkpy") == cli.EXIT_CAP
    assert "40 live views" in capsys.readouterr().out
    assert len(fake.requests) == before


@pytest.mark.skipif(not shutil.which("ffprobe"), reason="ffprobe is not installed")
async def test_a_stream_ffprobe_cannot_play_is_reported_as_not_playable(
    run, fake, capsys, monkeypatch, relay, certificate_authority
):
    await start_relay("blinkpy", relay, fake, monkeypatch, certificate_authority,
                      payload=synthetic_transport_stream(40), close_when_sent=True)
    run.sign_in("blinkpy")
    assert await run("live", "cam-1", "--seconds", "5", "-b", "blinkpy") == cli.EXIT_FAILED
    assert "Playable: NO" in capsys.readouterr().out
    assert results(run.out, "live")[0]["playable"] is False


# --------------------------------------------------------------------- storage
@both
async def test_storage_status_prints_the_usb_fields(name, run, fake, capsys):
    run.sign_in(name)
    assert await run("storage-status", "-b", name) == cli.EXIT_OK
    printed = capsys.readouterr().out
    assert "usb_state" in printed and "mounted" in printed and "usb_storage_full" in printed
    record = results(run.out, "storage-status")[0]
    assert record["fields"]["usb_state"] == "mounted" and record["missing"] == []
    assert fake.count("GET", "/local_storage/status") == 1
    assert fake.count("POST", "/local_storage") == 0
    scan_out(run.out)


@both
@pytest.mark.parametrize("word", ["eject", "mount"])
@pytest.mark.parametrize("confirm", [[], ["--confirm", "yes"], ["--confirm", "eject"]])
async def test_storage_changes_need_the_exact_confirmation_word(
    name, word, confirm, run, fake, capsys
):
    run.sign_in(name)
    assert await run(f"storage-{word}", "-b", name, *confirm) == cli.EXIT_USAGE
    assert "Nothing was sent" in capsys.readouterr().out
    assert fake.requests == []


@both
async def test_storage_eject_with_confirmation_is_one_command(name, run, fake, capsys):
    run.sign_in(name)
    assert await run("storage-eject", "-b", name, "--confirm", "EJECT") == cli.EXIT_OK
    assert fake.count("POST", "/local_storage/eject") == 1
    assert fake.count("POST", "/local_storage/mount") == 0
    assert fake.count("GET", "/local_storage/status") == 2  # before and after
    assert "Before: usb_state = mounted" in capsys.readouterr().out


# --------------------------------------------------------------------- sign-in
def paste_right_callback(app, show_input):
    redirect, state = app.access.login_expected_state()
    return f"{redirect}?code=auth-code-1&state={state}"


@both
async def test_login_is_one_exchange_and_prints_no_secret(name, run, fake, capsys, monkeypatch):
    monkeypatch.setattr(cli, "read_callback", paste_right_callback)
    assert await run("login", "-b", name) == cli.EXIT_OK
    printed = capsys.readouterr().out
    assert "/oauth/v2/authorize?" in printed and "private window" in printed
    assert "https://applinks.blink.com/signin/callback" in printed
    assert "Signed in with the" in printed and "No password was seen" in printed
    for secret in ("access-1", "refresh-1", "auth-code-1", fake_blink.EMAIL,
                   str(fake_blink.ACCOUNT)):
        assert secret not in printed
    assert len(fake.token_calls) == 1
    saved = (run.state / f"tokens.{name}.json").read_text(encoding="utf-8")
    assert "refresh-1" in saved and "password" not in saved.lower()
    record = results(run.out, "login")[0]
    assert record["ok"] and record["session"]["region"] == "prsg"
    scan_out(run.out)

    # A second `login` does not start another sign-in.
    assert await run("login", "-b", name) == cli.EXIT_OK
    assert "Already signed in" in capsys.readouterr().out
    assert len(fake.token_calls) == 1


@both
async def test_failed_login_is_reported_once_and_never_repeated(
    name, run, fake, capsys, monkeypatch
):
    fake.token_status = 400
    monkeypatch.setattr(cli, "read_callback", paste_right_callback)
    assert await run("login", "-b", name) == cli.EXIT_LOGIN
    printed = capsys.readouterr().out
    assert "Sign-in failed" in printed and "Nothing is retried" in printed
    assert len(fake.token_calls) == 1
    assert results(run.out, "login")[0]["ok"] is False


async def test_login_stops_after_four_attempts_in_an_hour(run, fake, capsys, monkeypatch):
    fake.token_status = 400
    monkeypatch.setattr(cli, "read_callback", paste_right_callback)
    codes = [await run("login", "-b", "mm") for _ in range(4)]
    codes += [await run("login", "-b", "blinkpy")]  # the brake is shared by both backends
    assert codes == [cli.EXIT_LOGIN] * 4 + [cli.EXIT_CAP]
    assert len(fake.token_calls) == 4
    printed = capsys.readouterr().out
    assert "locks an account" in printed
    assert printed.count("/oauth/v2/authorize?") == 4  # the fifth page was never offered


async def test_abandoned_login_sends_nothing(run, fake, capsys, monkeypatch):
    monkeypatch.setattr(cli, "read_callback", lambda app, show_input: None)
    assert await run("login", "-b", "blinkpy") == cli.EXIT_FAILED
    assert fake.requests == []
    assert results(run.out, "login")[0]["outcome"] == "abandoned"


@both
async def test_login_with_a_pin_asks_first_then_sends_and_checks_once(
    name, run, fake, capsys, monkeypatch
):
    fake.verification = {"client": True}
    monkeypatch.setattr(cli, "read_callback", paste_right_callback)
    answers = iter(["y", "123456"])
    monkeypatch.setattr(cli, "ask", lambda prompt: next(answers))
    assert await run("login", "-b", name) == cli.EXIT_OK
    assert fake.pins_sent == 1 and fake.count("POST", "/pin/verify") == 1
    assert "asks for a client verification PIN" in capsys.readouterr().out


@both
async def test_declined_pin_leaves_the_session_for_verify_pin(name, run, fake, capsys, monkeypatch):
    fake.verification = {"client": True}
    monkeypatch.setattr(cli, "read_callback", paste_right_callback)
    monkeypatch.setattr(cli, "ask", lambda prompt: "n")
    assert await run("login", "-b", name) == cli.EXIT_LOGIN
    assert fake.pins_sent == 0
    assert "verify-pin" in capsys.readouterr().out

    answers = iter(["123456"])
    monkeypatch.setattr(cli, "ask", lambda prompt: next(answers))
    assert await run("verify-pin", "-b", name) == cli.EXIT_OK
    assert fake.pins_sent == 1 and len(fake.token_calls) == 1  # no second sign-in
    assert await run("verify-pin", "-b", name) == cli.EXIT_OK
    assert "asks for no PIN" in capsys.readouterr().out
    assert fake.pins_sent == 1


def stub_app(redirect="https://applinks.blink.com/signin/callback", state="STATE123"):
    access = types.SimpleNamespace(login_expected_state=lambda: (redirect, state))
    return types.SimpleNamespace(access=access)


def test_a_bad_paste_can_be_redone_locally_but_only_three_times(monkeypatch, capsys):
    good = "https://applinks.blink.com/signin/callback?code=abc&state=STATE123"
    pastes = iter(["not an address", "https://applinks.blink.com/signin/callback?code=abc", good])
    monkeypatch.setattr(cli.getpass, "getpass", lambda prompt: next(pastes))
    assert cli.read_callback(stub_app(), show_input=False) == good

    pastes = iter(["https://evil.example/signin/callback?code=abc&state=STATE123"] * 5)
    monkeypatch.setattr(cli.getpass, "getpass", lambda prompt: next(pastes))
    assert cli.read_callback(stub_app(), show_input=False) is None
    assert len(list(pastes)) == 2  # exactly three were read
    assert "nothing was sent to Blink" in capsys.readouterr().out

    monkeypatch.setattr(cli.getpass, "getpass", lambda prompt: "   ")
    assert cli.read_callback(stub_app(), show_input=False) is None


def test_the_pasted_callback_is_never_echoed(monkeypatch, capsys):
    secret = "https://applinks.blink.com/signin/callback?code=SECRETCODE&state=WRONG"
    monkeypatch.setattr(cli.getpass, "getpass", lambda prompt: secret)
    cli.read_callback(stub_app(), show_input=False)
    assert "SECRETCODE" not in capsys.readouterr().out


# ---------------------------------------------------------------- guided run
async def test_guided_run_does_every_step_once_and_writes_the_report(
    run, fake, capsys, monkeypatch, relay, certificate_authority
):
    await start_relay("blinkpy", relay, fake, monkeypatch, certificate_authority,
                      payload=synthetic_transport_stream(40), repeat=True, interval_s=0.02)
    monkeypatch.setattr(cli, "read_callback", paste_right_callback)
    monkeypatch.setattr(cli, "ask", lambda prompt: "")  # Enter at every prompt
    assert await run("run", "-b", "blinkpy", "--seconds", "1") == cli.EXIT_OK

    assert len(fake.token_calls) == 1
    assert fake.count("POST", "/thumbnail") == 4
    assert fake.count("POST", "/liveview") == 4
    assert fake.count("POST", "/done") == 4
    assert fake.count("GET", "/local_storage/status") == 1
    assert fake.count("POST", "/local_storage") == 0
    report = (run.out / "H1_RESULTS.md").read_text(encoding="utf-8")
    for alias in ("cam-1", "cam-2", "cam-3", "bell-1"):
        assert f"| {alias} |" in report
    assert "signed_in" in report and "usb_state = mounted" in report
    assert scan_out(run.out) > 10
    assert_no_leak(capsys.readouterr().out, where="console", names=False)


async def test_guided_run_can_skip_and_stop(run, fake, capsys, monkeypatch):
    run.sign_in("madmachinations")
    answers = iter(["", "s", "q"])
    monkeypatch.setattr(cli, "ask", lambda prompt: next(answers))
    assert await run("run", "-b", "mm") == cli.EXIT_FAILED
    assert fake.count("POST", "/thumbnail") == 0 and fake.count("POST", "/liveview") == 0


# ---------------------------------------------------------------- local steps
async def test_status_and_report_use_no_network(run, fake, capsys, tmp_path):
    run.sign_in("blinkpy")
    await run("home", "-b", "blinkpy")
    sent = len(fake.requests)
    capsys.readouterr()

    common = ["--state-dir", str(run.state), "--out-dir", str(run.out)]
    assert cli.main(["status", *common]) == cli.EXIT_OK
    printed = capsys.readouterr().out
    assert "blinkpy: session saved" in printed and "current user only" in printed
    assert "madmachinations: no session saved" in printed
    assert "sign-in attempts in the last 24 h: 0" in printed
    assert_no_leak(printed, where="status output")

    assert cli.main(["report", *common]) == cli.EXIT_OK
    report = (run.out / "H1_RESULTS.md").read_text(encoding="utf-8")
    assert "## 1. H1 pass criteria" in report and "not run" in report
    assert "madmachinations login" in report  # listed under "Not run yet"
    assert_no_leak(report, where="report")
    assert len(fake.requests) == sent


def test_report_without_results_says_so(tmp_path, capsys):
    code = cli.main(["report", "--state-dir", str(tmp_path / "s"), "--out-dir", str(tmp_path / "o")])
    assert code == cli.EXIT_FAILED and "No results yet" in capsys.readouterr().out
