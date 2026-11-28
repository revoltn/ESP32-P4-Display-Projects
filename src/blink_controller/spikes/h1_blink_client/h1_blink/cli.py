"""Command line for spike H1. `uv run h1 --help` lists the steps.

Every step that talks to Blink does it once. Nothing here loops on a failure,
signs in by itself, or works around a cap: a step that fails prints why, saves
a result record, and returns a non-zero exit code.

Exit codes: 0 done, 1 the step failed, 2 wrong usage, 3 refused by a cap or
cooldown, 4 a person has to sign in (or enter a verification PIN).
"""

from __future__ import annotations

import argparse
import asyncio
import contextlib
import copy
import getpass
import json
import logging
import sys
import time
import webbrowser
from dataclasses import asdict
from pathlib import Path
from typing import Any

from . import backends, fsperm, probe, rules
from .callback import check_callback
from .interface import (
    BlinkAccess,
    CapRefused,
    NeedsLogin,
    NotInThisSpike,
    SpikeError,
    VerificationNeeded,
)
from .ledger import Ledger
from .live import run_live
from .model import Camera, Home, present_and_missing
from .redact import REGISTRY, RedactingFilter
from .reqlog import RequestLog, new_session
from .tokenstore import default_out_dir, default_state_dir
from .workspace import Workspace, stamp

EXIT_OK, EXIT_FAILED, EXIT_USAGE, EXIT_CAP, EXIT_LOGIN = 0, 1, 2, 3, 4
# Guided run: pause between two live views, so the sync module has let go of the
# previous session before it is asked for the next one.
RUN_PAUSE_S = 10.0


def say(text: str = "") -> None:
    """Print a line this tool composed, with known secrets scrubbed."""
    print(REGISTRY.scrub(text, free_text=False), flush=True)


def say_plain(text: str = "") -> None:
    """Print a fixed line or a local path exactly as written (never Blink data)."""
    print(text, flush=True)


def ask(prompt: str) -> str:
    try:
        return input(prompt).strip()
    except EOFError:
        return ""


# ------------------------------------------------------------------ arguments
def build_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--state-dir", type=Path, default=None, help=argparse.SUPPRESS)
    common.add_argument("--out-dir", type=Path, default=None, help=argparse.SUPPRESS)
    common.add_argument("--verbose", action="store_true", help="more progress messages")

    online = argparse.ArgumentParser(add_help=False, parents=[common])
    online.add_argument(
        "-b", "--backend", required=True,
        choices=[*backends.BACKENDS, *backends.ALIASES],
        help="which client library to use (mm = madmachinations, bp = blinkpy)",
    )

    parser = argparse.ArgumentParser(
        prog="h1",
        description="Spike H1: try two Blink cloud clients behind one interface.",
    )
    commands = parser.add_subparsers(dest="command", required=True, metavar="STEP")

    login = commands.add_parser(
        "login", parents=[online],
        help="sign in on Blink's own page (interactive, one attempt)",
    )
    login.add_argument("--again", action="store_true", help="replace an existing session")
    login.add_argument("--open-browser", action="store_true", help="open the sign-in page")
    login.add_argument(
        "--show-input", action="store_true",
        help="show the pasted callback address while typing (default: hidden)",
    )
    login.add_argument(
        "--oauth-profile", choices=["android", "ios"], default=None,
        help="blinkpy backend only; 'ios' is a fallback, see README",
    )

    verify = commands.add_parser(
        "verify-pin", parents=[online],
        help="finish a sign-in that stopped at Blink's verification PIN",
    )
    verify.add_argument(
        "--no-send", action="store_true", help="do not ask Blink for a new PIN first"
    )

    home = commands.add_parser("home", parents=[online], help="one home-screen read")
    home.add_argument(
        "--details", action="store_true",
        help="also read each camera's own status record where the library can (GETs)",
    )
    home.add_argument("--keep-names", action="store_true", help="keep names in saved JSON")

    snapshot = commands.add_parser(
        "snapshot", parents=[online], help="ask a camera for a new picture and wait for it"
    )
    snapshot.add_argument("camera", help="alias (cam-1, bell-1) or name, as `home` prints them")

    live = commands.add_parser(
        "live", parents=[online], help="record a live view to an MPEG-TS file"
    )
    live.add_argument("camera", help="alias (cam-1, bell-1) or name, as `home` prints them")
    live.add_argument(
        "--seconds", type=int, required=True, metavar="N",
        help=f"seconds to record after the first video, 1 to {rules.LIVE_MAX_SECONDS}",
    )
    live.add_argument(
        "--token", choices=["real", "empty"], default="real",
        help="what goes into the relay's token field (default: Blink's live-view token)",
    )

    storage = commands.add_parser(
        "storage-status", parents=[online],
        help="read the sync module's view of its USB drive (read-only)",
    )
    storage.add_argument("--sync-module", default=None, help="alias or name, if more than one")

    for word, text in (("eject", "safely eject"), ("mount", "mount")):
        change = commands.add_parser(
            f"storage-{word}", parents=[online],
            help=f"spike H3: tell the sync module to {text} its USB drive",
        )
        change.add_argument("--sync-module", default=None, help="alias or name")
        change.add_argument(
            "--confirm", default="", metavar=word.upper(),
            help=f"must be exactly {word.upper()}",
        )

    commands.add_parser(
        "report", parents=[common], help="write out/H1_RESULTS.md from the saved results"
    )
    commands.add_parser(
        "status", parents=[common], help="show saved sessions and cooldowns (no network)"
    )

    guided = commands.add_parser(
        "run", parents=[online],
        help="guided: sign-in, home, snapshots, live views, storage status, report",
    )
    guided.add_argument("--seconds", type=int, default=20, metavar="N")
    guided.add_argument("--open-browser", action="store_true")
    guided.add_argument("--show-input", action="store_true")
    return parser


# ---------------------------------------------------------------- application
class App:
    """One command-line run: folders, HTTP session, backend, ledger."""

    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.backend_name = backends.canonical(args.backend)
        self.workspace = Workspace(
            args.state_dir or default_state_dir(), args.out_dir or default_out_dir()
        )
        self.log = RequestLog()
        self.session = None
        self.access: BlinkAccess | None = None
        self.ledger: Ledger | None = None
        self.last_home: Home | None = None

    async def __aenter__(self) -> App:
        self.workspace.prepare()
        self.ledger = Ledger(self.workspace.ledger_path)
        self.session = new_session(self.log)
        options: dict[str, Any] = {}
        if getattr(self.args, "oauth_profile", None):
            options["oauth_profile"] = self.args.oauth_profile
        self.access = backends.create(
            self.backend_name, self.session, self.workspace.token_store(self.backend_name),
            self.log, **options,
        )
        return self

    async def __aexit__(self, *exc: object) -> None:
        if self.access is not None:
            await self.access.close()
        if self.session is not None:
            await self.session.close()

    def record(self, step: str, mark: int, **fields: Any) -> Path:
        return self.workspace.save_result(
            {
                "step": step,
                "backend": self.backend_name,
                "library": self.access.library,
                "requests": self.log.since(mark),
                **fields,
            }
        )

    async def home(self) -> Home:
        self.last_home = self.workspace.apply_aliases(await self.access.home())
        return self.last_home


def camera_note(camera: Camera) -> dict[str, Any]:
    return {"alias": camera.alias, "kind": camera.kind, "type": camera.type}


def explain(error: BaseException) -> str:
    if isinstance(error, (SpikeError, NotInThisSpike, LookupError, fsperm.InsecureStore)):
        return str(error)
    # Anything else is a library or programming error. Its text can quote
    # addresses, so only the type is shown.
    return f"unexpected {type(error).__name__} inside the library"


def exit_code_for(error: BaseException) -> int:
    if isinstance(error, (NeedsLogin, VerificationNeeded)):
        return EXIT_LOGIN
    if isinstance(error, CapRefused):
        return EXIT_CAP
    return EXIT_FAILED


# ----------------------------------------------------------------------- login
def read_callback(app: App, show_input: bool) -> str | None:
    """Read the pasted callback address. A paste that is plainly not the callback
    (wrong address, cut short) can be redone up to three times, because nothing
    has been sent to Blink yet. The exchange itself happens once."""
    redirect, state = app.access.login_expected_state()
    for attempt in range(3):
        if show_input:
            text = ask("Callback address: ")
        else:
            try:
                text = getpass.getpass("Callback address (hidden): ").strip()
            except (EOFError, KeyboardInterrupt):
                text = ""
        text = text.strip().strip("\"'")
        if not text:
            say("Nothing was entered. Sign-in abandoned; nothing was sent to Blink.")
            return None
        try:
            check_callback(text, redirect, state)
            return text
        except SpikeError as error:
            left = 2 - attempt
            say(f"That does not look right: {error}.")
            if left:
                say(f"Paste the whole address again ({left} more local tries).")
    say("Sign-in abandoned; nothing was sent to Blink. Start `login` again for a new page.")
    return None


async def pin_round(app: App, kind: str, *, send: bool) -> None:
    """One PIN: optionally ask Blink to send it, check it once, look once."""
    access = app.access
    if send:
        app.ledger.begin_login()  # a PIN is a text message or mail too
        await access.verification_send(kind)
        say("Blink has been asked to send a PIN.")
    pin = ask("Verification PIN: ")
    if not pin:
        raise SpikeError("no PIN entered; run verify-pin when you have it")
    await access.verification_submit(kind, pin)
    await access.verification_check()


async def do_login(app: App, *, again: bool, open_browser: bool, show_input: bool) -> int:
    access, mark = app.access, app.log.mark()
    summary = access.session_summary()
    if summary.get("signed_in") and not again:
        say(f"Already signed in with the {app.backend_name} backend. Nothing was sent.")
        say("Check it with `home`. To replace the session: login --again")
        return EXIT_OK
    app.ledger.begin_login()

    url = access.login_start()
    redirect, _ = access.login_expected_state()
    say_plain("")
    say_plain("1. Open this address in a desktop browser (a private window is best):")
    say_plain("")
    say_plain(url)  # the owner's own sign-in address; it carries no token or password
    say_plain("")
    say_plain("2. Sign in to Blink there, including the code Blink sends you.")
    say_plain("3. The browser ends on a page that fails or says the browser is not supported.")
    say_plain("   That is expected. Copy the whole address from the address bar; it starts with")
    say_plain(f"   {redirect}")
    if not redirect.startswith("https://"):
        say_plain("   A browser cannot open that kind of address. Open the developer tools")
        say_plain("   (F12), Network tab, before signing in, and copy it from the last request.")
    say_plain("4. Paste it here within 15 minutes. It is used once and not stored.")
    say_plain("")
    if open_browser:
        webbrowser.open(url)

    callback = await asyncio.to_thread(read_callback, app, show_input)
    if callback is None:
        app.record("login", mark, ok=False, outcome="abandoned", error=None)
        return EXIT_FAILED
    REGISTRY.add(callback)

    outcome, error, code = "signed_in", None, EXIT_OK
    try:
        try:
            await access.login_complete(callback)
        except VerificationNeeded as needed:
            say(f"Signed in, but Blink asks for a {needed.kind} verification PIN.")
            answer = ask("Ask Blink to send the PIN now? [y/N] ")
            if answer.lower() not in ("y", "yes"):
                raise
            await pin_round(app, needed.kind, send=True)
    except VerificationNeeded as needed:
        outcome, error, code = "verification_needed", str(needed), EXIT_LOGIN
        say("The session is saved. Finish later with: verify-pin")
    except (SpikeError, fsperm.InsecureStore) as problem:
        outcome, error, code = "failed", explain(problem), exit_code_for(problem)
    except Exception as problem:
        outcome, error, code = "failed", explain(problem), EXIT_FAILED

    summary = access.session_summary()
    app.record(
        "login", mark, ok=code == EXIT_OK, outcome=outcome, error=error,
        session={k: summary.get(k) for k in ("signed_in", "region", "oauth_profile")},
    )
    if code == EXIT_OK:
        say(f"Signed in with the {app.backend_name} backend; region host '{summary.get('region')}'.")
        say("The session is saved in state/ (readable by you only). No password was seen.")
    elif outcome == "failed":
        say(f"Sign-in failed: {error}")
        say("Nothing is retried. See README, 'When a step fails', before trying again.")
    return code


async def do_verify_pin(app: App, *, send: bool) -> int:
    mark = app.log.mark()
    try:
        await app.access.verification_check()
        say("Blink asks for no PIN. Nothing to do.")
        app.record("verify-pin", mark, ok=True, outcome="not_needed", error=None)
        return EXIT_OK
    except VerificationNeeded as needed:
        kind = needed.kind
    say(f"Blink asks for a {kind} verification PIN.")
    await pin_round(app, kind, send=send)
    say("Verified.")
    app.record("verify-pin", mark, ok=True, outcome="verified", error=None)
    return EXIT_OK


# ------------------------------------------------------------------------ home
def _cell(value: Any) -> str:
    return "-" if value is None else str(value)


def print_home(home: Home) -> None:
    say(f"Read with: {home.endpoint}")
    for network in home.networks:
        armed = {True: "armed", False: "disarmed", None: "unknown"}[network.armed]
        say(f"System {network.alias} \"{network.name}\": {armed}, "
            f"time zone {_cell(network.fields.get('time_zone'))}")
    for module in home.sync_modules:
        fields = module.fields
        say(
            f"Sync module {module.alias} \"{module.name}\": type {_cell(fields['type'])}, "
            f"firmware {_cell(fields['firmware'])}, status {_cell(fields['status'])}, "
            f"wifi {_cell(fields['wifi_signal'])}, local storage "
            f"{_cell(fields['local_storage_status'])} (enabled {_cell(fields['local_storage_enabled'])}, "
            f"compatible {_cell(fields['local_storage_compatible'])})"
        )
    say("")
    say(f"{'alias':<8}{'kind':<10}{'type':<12}{'firmware':<10}{'status':<9}{'battery':<9}"
        f"{'volts':<7}{'wifi':<6}{'link':<6}{'temp':<6}name")
    for camera in home.cameras:
        f = camera.fields
        say(
            f"{camera.alias:<8}{camera.kind:<10}{_cell(camera.type):<12}"
            f"{_cell(f['firmware']):<10}{_cell(f['status']):<9}{_cell(f['battery_state']):<9}"
            f"{_cell(f['battery_voltage']):<7}{_cell(f['wifi_signal']):<6}"
            f"{_cell(f['sync_link_signal']):<6}{_cell(f['temperature']):<6}{camera.name}"
        )
    say("")
    for camera in home.cameras:
        _, missing = present_and_missing(camera.fields)
        if missing:
            say(f"{camera.alias}: not in the home screen: {', '.join(missing)}")


def home_devices(home: Home) -> list[dict[str, Any]]:
    devices = []
    for camera in home.cameras:
        present, missing = present_and_missing(camera.fields)
        devices.append(
            {
                **camera_note(camera),
                "online": camera.online,
                "present": present,
                "missing": missing,
                "library_model_attributes": home.library_view.get(camera.key, []),
            }
        )
    for module in home.sync_modules:
        present, missing = present_and_missing(module.fields)
        devices.append(
            {"alias": module.alias, "kind": "sync_module", "type": module.fields.get("type"),
             "present": present, "missing": missing}
        )
    for network in home.networks:
        present, missing = present_and_missing(network.fields)
        devices.append(
            {"alias": network.alias, "kind": "system", "armed": network.armed,
             "present": present, "missing": missing}
        )
    return devices


def home_document(home: Home) -> dict:
    """The raw reply with each row tagged by its alias, ready for redaction."""
    document = copy.deepcopy(home.raw)
    aliases = {(c.kind, c.id): c.alias for c in home.cameras}
    for group, kind in (("cameras", "camera"), ("doorbells", "doorbell"), ("owls", "owl")):
        for row in document.get(group) or []:
            if isinstance(row, dict) and (kind, row.get("id")) in aliases:
                row["_h1_alias"] = aliases[(kind, row.get("id"))]
    return document


async def do_home(app: App, *, details: bool, keep_names: bool) -> int:
    mark = app.log.mark()
    home = await app.home()
    print_home(home)
    saved = app.workspace.save_redacted_json(
        f"home_{app.backend_name}_{stamp()}.redacted.json", home_document(home),
        keep_names=keep_names,
    )
    app.record(
        "home", mark, ok=True, outcome="read", error=None, endpoint=home.endpoint,
        devices=home_devices(home), saved=saved.name,
    )
    say(f"Saved (redacted): out/{saved.name}")
    if details:
        await do_camera_details(app, home, keep_names=keep_names)
    return EXIT_OK


async def do_camera_details(app: App, home: Home, *, keep_names: bool) -> None:
    for camera in home.cameras:
        mark = app.log.mark()
        try:
            config = await app.access.camera_config(camera)
        except Exception as error:
            say(f"{camera.alias}: per-camera status read failed: {explain(error)}")
            app.record("camera-config", mark, ok=False, outcome="failed",
                       error=explain(error), camera=camera_note(camera))
            continue
        if config is None:
            say(f"{camera.alias}: this library has no per-camera status read for a {camera.kind}")
            app.record("camera-config", mark, ok=False, outcome="not_supported", error=None,
                       camera=camera_note(camera))
            continue
        present, missing = present_and_missing(config["fields"])
        gained = sorted(set(present) - set(present_and_missing(camera.fields)[0]))
        saved = app.workspace.save_redacted_json(
            f"camera-config_{app.backend_name}_{camera.alias}_{stamp()}.redacted.json",
            config["raw"], keep_names=keep_names,
        )
        say(f"{camera.alias}: per-camera read adds: {', '.join(gained) or 'nothing'}"
            + (f"; still missing: {', '.join(missing)}" if missing else ""))
        app.record(
            "camera-config", mark, ok=True, outcome="read", error=None,
            camera=camera_note(camera), endpoint=config["endpoint"], present=present,
            missing=missing, gained_over_home=gained, saved=saved.name,
        )


def refuse_early(app: App, selector: str, what: str) -> None:
    """When the camera is named by an alias we already know, ask the local ledger
    before anything at all is sent. Raises CapRefused."""
    key = app.workspace.key_for_alias(selector)
    if key is None:
        return
    network_id = int(key.split("_", 1)[0])
    if what == "live":
        app.ledger.check_live(key, network_id)
    else:
        app.ledger.check_snapshot(key, network_id)


# -------------------------------------------------------------------- snapshot
async def do_snapshot(app: App, selector: str) -> int:
    refuse_early(app, selector, "snapshot")
    mark = app.log.mark()
    home = await app.home()
    camera = home.camera(selector)
    app.ledger.begin_snapshot(camera.key, camera.network_id)
    say(f"Asking {camera.alias} ({camera.kind}, type {_cell(camera.type)}) for a new picture ...")
    try:
        result = await app.access.snapshot(camera)
    except Exception as error:
        app.record("snapshot", mark, ok=False, outcome="failed", error=explain(error),
                   camera=camera_note(camera))
        say(f"Snapshot failed: {explain(error)}")
        return exit_code_for(error)

    saved = None
    if result.image:
        suffix = "" if result.ok else "_UNCHANGED"
        path = app.workspace.out_path(
            f"snapshot_{app.backend_name}_{camera.alias}_{stamp()}{suffix}.jpg"
        )
        path.write_bytes(result.image)
        saved = path.name
    timings = {
        "request_s": result.t_request_s, "command_complete_s": result.t_command_s,
        "reference_changed_s": result.t_reference_s, "total_s": result.t_total_s,
    }
    app.record(
        "snapshot", mark, ok=result.ok, outcome=result.outcome, error=None,
        camera=camera_note(camera), timings=timings, rereads=result.rereads,
        reference_changed=result.reference_changed,
        command_id_in_reply=result.command_id_present,
        image_bytes=len(result.image) if result.image else 0, saved=saved,
    )
    if result.ok:
        say(f"New picture after {result.t_total_s:.1f} s "
            f"(reference changed at {result.t_reference_s:.1f} s, re-read {result.rereads}x).")
        say(f"Saved: out/{saved}")
        return EXIT_OK
    if result.outcome == "reference_unchanged":
        say(f"The thumbnail reference did not change in {result.rereads} re-reads "
            f"({result.t_total_s:.1f} s). By rule B12 this is not a new picture.")
        if saved:
            say(f"The picture Blink has now is saved for you to look at: out/{saved}")
    else:
        say("The reference changed but the picture could not be downloaded as a JPEG.")
    return EXIT_FAILED


# ------------------------------------------------------------------------ live
async def do_live(app: App, selector: str, seconds: int, token_mode: str) -> int:
    refuse_early(app, selector, "live")
    mark = app.log.mark()
    home = await app.home()
    camera = home.camera(selector)
    out_file = app.workspace.out_path(f"live_{app.backend_name}_{camera.alias}_{stamp()}.ts")
    say(f"Opening a live view on {camera.alias} ({camera.kind}, type {_cell(camera.type)}) "
        f"for {seconds} s. Ctrl+C once ends it cleanly.")
    result = await run_live(
        app.access, camera, seconds=seconds, out_file=out_file, ledger=app.ledger,
        token_mode=token_mode,
    )
    checked: dict[str, Any] = {}
    if result.bytes:
        checked = await asyncio.to_thread(probe.probe, out_file)
    playable = checked.get("playable") if checked else False
    details = asdict(result)
    app.record(
        "live", mark, ok=bool(playable) and not result.failed, outcome=result.outcome,
        error=result.reason, camera=camera_note(camera), live=details, ffprobe=checked,
        playable=playable,
    )
    if result.t_first_byte_s is not None:
        say(f"Time to first byte: {result.t_first_byte_s:.1f} s "
            f"(request answered at {result.t_ticket_s:.1f} s, relay ready at "
            f"{result.t_connected_s:.1f} s)")
    say(f"Received: {result.bytes:,} bytes in {result.chunks:,} pieces"
        + (f" over {result.t_streaming_s:.1f} s" if result.t_streaming_s is not None else ""))
    say(f"Ended: {result.outcome}" + (f" ({result.reason})" if result.reason else ""))
    say(f"Teardown: STOP {'sent' if result.stop_sent else 'not sent'}, "
        f"command done {result.command_done}")
    if checked:
        say(f"ffprobe: {checked['summary']}")
        verdict = {True: "yes", False: "NO", None: "not checked"}[checked["playable"]]
        say(f"Playable: {verdict}")
        say(f"Saved: out/{out_file.name}")
    if result.failed:
        say(f"This camera now rests for {rules.LIVE_FAIL_COOLDOWN_S:.0f} s. Nothing is retried.")
        return EXIT_FAILED
    # Without ffprobe there is no verdict; the recording itself did not fail.
    return EXIT_FAILED if playable is False else EXIT_OK


# --------------------------------------------------------------------- storage
_STORAGE_FIELDS = (
    "usb_state", "usb_storage_used", "usb_storage_full", "storage_warning",
    "usb_format_compatible", "enabled", "sm_backup_enabled", "sm_backup_in_progress",
    "last_backup_completed", "last_backup_result",
)


def print_storage(status: dict) -> None:
    for name in _STORAGE_FIELDS:
        say(f"  {name:<24}{_cell(status.get(name)) if name in status else '(not in reply)'}")
    extra = sorted(set(status) - set(_STORAGE_FIELDS) - {"network_id", "sync_module_id"})
    if extra:
        say(f"  other fields in the reply: {', '.join(extra)}")


async def do_storage_status(app: App, selector: str | None) -> int:
    mark = app.log.mark()
    home = await app.home()
    module = home.sync_module(selector)
    status = await app.access.storage_status(module)
    REGISTRY.add_document(status)
    say(f"Local storage as sync module {module.alias} reports it:")
    print_storage(status)
    saved = app.workspace.save_redacted_json(
        f"storage-status_{app.backend_name}_{stamp()}.redacted.json", status, keep_names=False
    )
    app.record(
        "storage-status", mark, ok=True, outcome="read", error=None,
        sync_module={"alias": module.alias},
        fields={name: status.get(name) for name in _STORAGE_FIELDS if name in status},
        missing=[name for name in _STORAGE_FIELDS if name not in status], saved=saved.name,
    )
    return EXIT_OK


async def do_storage_change(app: App, word: str, selector: str | None, confirm: str) -> int:
    if confirm != word.upper():
        say(f"storage-{word} is part of spike H3 and changes what the sync module does with")
        say("its USB drive. After an eject, clips are not saved locally until the drive is")
        say("mounted again or re-plugged." if word == "eject" else
            "its USB drive. It asks the module to take the drive back into use.")
        say(f"Nothing was sent. To really do it, add: --confirm {word.upper()}")
        return EXIT_USAGE
    mark = app.log.mark()
    home = await app.home()
    module = home.sync_module(selector)
    before = await app.access.storage_status(module)
    say(f"Before: usb_state = {_cell(before.get('usb_state'))}")
    call = app.access.storage_eject if word == "eject" else app.access.storage_mount
    ref = await call(module)
    if ref is not None:
        await app.access.wait_command(ref)
    after = await app.access.storage_status(module)
    say(f"After:  usb_state = {_cell(after.get('usb_state'))}")
    app.record(
        f"storage-{word}", mark, ok=True, outcome="sent", error=None,
        sync_module={"alias": module.alias}, command_id_in_reply=ref is not None,
        usb_state_before=before.get("usb_state"), usb_state_after=after.get("usb_state"),
    )
    return EXIT_OK


# ---------------------------------------------------------------------- guided
async def do_run(app: App, args: argparse.Namespace) -> int:
    """The whole of H1 for one backend, a step at a time. A failed step is
    recorded and the run moves on; no step is ever done twice."""
    say(f"Guided run with the {app.backend_name} backend. Each step waits for Enter.")
    if not app.access.session_summary().get("signed_in"):
        code = await do_login(app, again=False, open_browser=args.open_browser,
                              show_input=args.show_input)
        if code != EXIT_OK:
            say("Stopping: without a session there is nothing more to try.")
            return code

    async def step(title: str, action) -> str:
        answer = ask(f"\nNext: {title}. Enter = go, s = skip, q = stop: ").lower()
        if answer == "q":
            return "stop"
        if answer == "s":
            return "skipped"
        try:
            code = await action()
            return "ok" if code == EXIT_OK else "failed"
        except (NeedsLogin, VerificationNeeded) as error:
            say(f"Stopped: {explain(error)}. A person has to sign in or verify.")
            return "stop"
        except Exception as error:
            say(f"Step failed: {explain(error)}")
            return "failed"

    if await step("read the home screen",
                  lambda: do_home(app, details=True, keep_names=False)) == "stop":
        return EXIT_FAILED
    home = app.last_home
    if home is None:
        say("No home screen, so no cameras to try. Stopping.")
        return EXIT_FAILED

    for camera in home.cameras:
        title = f"snapshot on {camera.alias} \"{camera.name}\""
        if await step(title, lambda c=camera: do_snapshot(app, c.alias)) == "stop":
            return EXIT_FAILED
    for camera in home.cameras:
        title = f"{args.seconds} s live view on {camera.alias} \"{camera.name}\""
        outcome = await step(
            title, lambda c=camera: do_live(app, c.alias, args.seconds, "real")
        )
        if outcome == "stop":
            return EXIT_FAILED
        if outcome != "skipped":
            say(f"Pausing {RUN_PAUSE_S:.0f} s before the next command to the sync module.")
            await asyncio.sleep(RUN_PAUSE_S)
    await step("read the sync module's storage status", lambda: do_storage_status(app, None))
    from .report import write_report

    path = write_report(app.workspace)
    say_plain(f"\nReport written: {path}")
    return EXIT_OK


# ------------------------------------------------------------------ local only
def do_status(args: argparse.Namespace) -> int:
    workspace = Workspace(args.state_dir or default_state_dir(), args.out_dir or default_out_dir())
    say_plain(f"State folder: {workspace.state_dir}")
    say_plain(f"Output folder: {workspace.out_dir}")
    for name in backends.BACKENDS:
        path = workspace.token_store(name).path
        if not path.is_file():
            say(f"{name}: no session saved")
            continue
        private, detail = fsperm.owner_only(path)
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            data = {}
        expiry = data.get("expires_at") or data.get("expiration_date")
        signed_in = bool(data.get("refresh_token"))
        left = f"{int(expiry - time.time())} s" if expiry else "unknown"
        say(f"{name}: {'session saved' if signed_in else 'sign-in not finished'}; "
            f"access token valid for {left}; file access: {detail}"
            + ("" if private else "  <-- NOT private"))
    for line in Ledger(workspace.ledger_path).describe(workspace.alias_map()):
        say(line)
    for tool in ("ffprobe", "ffmpeg"):
        say(f"{tool}: {probe.tool_version(tool) or 'NOT FOUND'}")
    return EXIT_OK


def do_report(args: argparse.Namespace) -> int:
    from .report import write_report

    workspace = Workspace(args.state_dir or default_state_dir(), args.out_dir or default_out_dir())
    if not (workspace.out_dir / "results").is_dir():
        say("No results yet: run some steps first.")
        return EXIT_FAILED
    path = write_report(workspace)
    say_plain(f"Report written: {path}")
    say("That one file is what to hand back. It holds no ids, serials, tokens or addresses.")
    return EXIT_OK


# ------------------------------------------------------------------------ main
async def run_online(args: argparse.Namespace) -> int:
    async with App(args) as app:
        command = args.command
        if command == "login":
            return await do_login(app, again=args.again, open_browser=args.open_browser,
                                  show_input=args.show_input)
        if command == "verify-pin":
            return await do_verify_pin(app, send=not args.no_send)
        if command == "home":
            return await do_home(app, details=args.details, keep_names=args.keep_names)
        if command == "snapshot":
            return await do_snapshot(app, args.camera)
        if command == "live":
            return await do_live(app, args.camera, args.seconds, args.token)
        if command == "storage-status":
            return await do_storage_status(app, args.sync_module)
        if command in ("storage-eject", "storage-mount"):
            return await do_storage_change(
                app, command.split("-", 1)[1], args.sync_module, args.confirm
            )
        if command == "run":
            return await do_run(app, args)
    return EXIT_USAGE


def configure_logging(verbose: bool) -> None:
    root = logging.getLogger()
    if not root.handlers:
        handler = logging.StreamHandler(sys.stderr)
        handler.setFormatter(logging.Formatter("%(levelname)s %(name)s: %(message)s"))
        root.addHandler(handler)
    # Whatever prints log records, the libraries' messages pass the scrubber first.
    for handler in root.handlers:
        if not any(isinstance(item, RedactingFilter) for item in handler.filters):
            handler.addFilter(RedactingFilter())
    # Library loggers never go below INFO: blinkpy's DEBUG output includes tokens.
    root.setLevel(logging.INFO if verbose else logging.WARNING)
    logging.getLogger("h1_blink").setLevel(logging.DEBUG if verbose else logging.WARNING)


def main(argv: list[str] | None = None) -> int:
    # A camera name the console code page cannot show must not end the run.
    for stream in (sys.stdout, sys.stderr):
        with contextlib.suppress(AttributeError, ValueError, OSError):
            stream.reconfigure(errors="replace")
    parser = build_parser()
    args = parser.parse_args(argv)
    configure_logging(args.verbose)
    if args.command == "live" and not 1 <= args.seconds <= rules.LIVE_MAX_SECONDS:
        parser.error(f"--seconds must be between 1 and {rules.LIVE_MAX_SECONDS}")
    if args.command == "run" and not 1 <= args.seconds <= rules.LIVE_MAX_SECONDS:
        parser.error(f"--seconds must be between 1 and {rules.LIVE_MAX_SECONDS}")
    if args.command == "status":
        return do_status(args)
    if args.command == "report":
        return do_report(args)
    try:
        return asyncio.run(run_and_explain(args))
    except KeyboardInterrupt:
        say("Interrupted.")
        return EXIT_FAILED


async def run_and_explain(args: argparse.Namespace) -> int:
    """Run one online command; turn every failure into a message and an exit code."""
    try:
        return await run_online(args)
    except NeedsLogin as error:
        say(f"Not signed in: {error}")
        say("A person has to sign in: uv run h1 login -b "
            f"{backends.canonical(args.backend)} --again")
        say("This tool never signs in by itself. Read 'When a step fails' in README.md first.")
        return EXIT_LOGIN
    except VerificationNeeded as error:
        say(f"{error}. Run: uv run h1 verify-pin -b {backends.canonical(args.backend)}")
        return EXIT_LOGIN
    except CapRefused as error:
        say(f"Refused; no command was sent to any camera: {error}")
        return EXIT_CAP
    except (SpikeError, NotInThisSpike, LookupError, fsperm.InsecureStore) as error:
        say(f"Failed: {error}")
        return EXIT_FAILED
    except Exception as error:
        say(f"Failed: {explain(error)}. Run again with --verbose for the library's own messages.")
        return EXIT_FAILED


if __name__ == "__main__":
    sys.exit(main())
