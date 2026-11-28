"""A stand-in for Blink's REST and token services on 127.0.0.1.

Reply shapes come from two places, and every value in them is invented:

* the decompiled-app API contract shipped by homebridge-blink-cameras-new-api
  (docs/api-contract/blink-59.2-29823413.json): HomeScreen, CamerasV3,
  DoorbellsV3, SyncModulesV3, NetworksV3, LiveViewCommandResponse,
  LocalStorageStatusResponse, Kommand, TierInfo, Account;
* the libraries' own test fixtures: blinkpy tests/test_livestream.py (live-view
  reply, command poll with status_code 908 and a child command) and
  madmachinations tests/test_client.py and tests/test_snapshots.py.

Both libraries' spellings of each call are served, because they differ.
"""

from __future__ import annotations

import asyncio
import copy
import json
import re
from typing import Any

from aiohttp import web

ACCOUNT = 310101
CLIENT = 720202
NETWORK = 45001
SYNC_MODULE = 88001
CAM_OUTDOOR4 = 600001
CAM_OUTDOOR3 = 600002
CAM_THIRD = 600003
DOORBELL = 700001
EMAIL = "owner@example.test"
SERIALS = {
    CAM_OUTDOOR4: "G8T1TEST00000001",
    CAM_OUTDOOR3: "G8T1TEST00000002",
    CAM_THIRD: "G8T1TEST00000003",
    DOORBELL: "G8T1TEST00000004",
    SYNC_MODULE: "G8T1TEST00000099",
}
JPEG = b"\xff\xd8\xff\xe0" + b"fake-jpeg" * 20 + b"\xff\xd9"
LIVEVIEW_TOKEN = "LiveViewTokenForTests01"


def _camera(ident: int, name: str, kind: str) -> dict:
    """CamerasV3 from the contract, plus the fields blinkpy reads when present."""
    return {
        "id": ident,
        "network_id": NETWORK,
        "name": name,
        "serial": SERIALS[ident],
        "type": kind,
        "status": "done",
        "enabled": True,
        "battery": "ok",
        "signals": {"lfr": 5, "wifi": 4, "temp": 71, "battery": 3},
        "thumbnail": (
            f"/api/v3/media/accounts/{ACCOUNT}/networks/{NETWORK}/{kind}/{ident}"
            "/thumbnail/thumbnail.jpg?ts=1700000000&ext="
        ),
        "updated_at": "2026-11-20T01:02:03+00:00",
        "created_at": "2026-01-01T00:00:00+00:00",
        "usage_rate": False,
        "issues": [],
        "color": "black",
    }


def default_homescreen() -> dict:
    doorbell = _camera(DOORBELL, "Front Door", "lotus")
    doorbell.update(fw_version="12.80", onboarded=True, doorbell_mode="lfr")
    return {
        "account": {"id": ACCOUNT, "email_verified": True},
        "networks": [
            {
                "id": NETWORK, "name": "12 Example Street", "armed": True,
                "time_zone": "Australia/Brisbane", "dst": False, "lv_save": False,
            }
        ],
        "sync_modules": [
            {
                "id": SYNC_MODULE, "network_id": NETWORK, "name": "Hallway Module",
                "serial": SERIALS[SYNC_MODULE], "type": "sm2", "subtype": "vinnie",
                "fw_version": "4.5.11", "status": "online", "wifi_strength": 5,
                "local_storage_status": "active", "local_storage_enabled": True,
                "local_storage_compatible": True, "last_hb": "2026-11-20T01:02:00+00:00",
                "updated_at": "2026-11-20T01:02:03+00:00",
            }
        ],
        "cameras": [
            _camera(CAM_OUTDOOR4, "Driveway", "sedona"),
            _camera(CAM_OUTDOOR3, "Back Yard", "catalina"),
            _camera(CAM_THIRD, "Side Gate", "sedona"),
        ],
        "doorbells": [doorbell],
        "owls": [],
        "video_stats": {"storage": 0, "auto_delete_days": 30},
        "device_limits": {"camera": 10, "total_devices": 20},
    }


def liveview_reply(server: str, command_id: int = 987654321) -> dict:
    """blinkpy tests/test_livestream.py `livestream_response`, with our relay."""
    return {
        "command_id": command_id,
        "join_available": True,
        "join_state": "available",
        "server": server,
        "duration": 300,
        "extended_duration": 5400,
        "continue_interval": 300,
        "continue_warning": 0,
        "polling_interval": 15,
        "submit_logs": True,
        "new_command": True,
        "media_id": None,
        "options": {"poor_connection": False},
        "liveview_token": LIVEVIEW_TOKEN,
    }


STORAGE_STATUS = {
    # LocalStorageStatusResponse from the contract.
    "enabled": True,
    "usb_state": "mounted",
    "usb_storage_used": 12,
    "usb_storage_full": False,
    "storage_warning": 0,
    "usb_format_compatible": True,
    "sm_backup_enabled": False,
    "sm_backup_in_progress": False,
    "last_backup_completed": None,
    "last_backup_result": None,
    "network_id": NETWORK,
    "sync_module_id": SYNC_MODULE,
}


class FakeBlink:
    def __init__(self) -> None:
        self.homescreen = default_homescreen()
        self.requests: list[dict[str, Any]] = []
        self.token_calls: list[dict[str, str]] = []
        self.token_status = 200
        self.token_error = "invalid_grant"
        self.valid_access: set[str] = {"access-0"}
        self.tier_statuses: list[int] = []  # statuses to answer before a 200
        self.verification: dict[str, bool] = {}
        self.pins_sent = 0
        self.command_polls_until_complete = 1
        self.command_polls: dict[int, int] = {}
        self.snapshot_status = 200
        self.snapshot_delay_s = 0.0  # a doorbell busy recording at a press answers late (hub doorbell picture tests)
        self.snapshot_returns_command = True
        self.rereads_until_new_thumbnail = 2
        self._rereads_left: dict[int, int] = {}
        self.thumbnail_status = 200
        self.liveview_status = 200
        self.relay_url = "immis://127.0.0.1:443/CONNTEST00001__IMDS_G8T1TEST00000001?client_id=4242"
        self.liveview_extra: dict[str, Any] = {}
        self.live_command_ends_after_polls: int | None = None
        self.storage_status = 200
        self.fail_once: list[tuple[str, str, int]] = []  # (method, path fragment, status)
        self.next_command = 5000
        self.client_id_header = str(CLIENT)  # hub tests: Blink may send another form
        self.push_update_status = 204  # POST /clients/{id}/update (spike H4)
        self.push_ack_status = 200  # POST /api/v2/notification
        self.root = ""
        self._runner: web.AppRunner | None = None

    # ------------------------------------------------------------------ server
    async def start(self) -> None:
        app = web.Application()
        app.router.add_route("*", "/{tail:.*}", self._handle)
        self._runner = web.AppRunner(app)
        await self._runner.setup()
        site = web.TCPSite(self._runner, "127.0.0.1", 0)
        await site.start()
        self.root = f"http://127.0.0.1:{self._runner.addresses[0][1]}"

    async def stop(self) -> None:
        if self._runner:
            await self._runner.cleanup()

    @property
    def token_url(self) -> str:
        return f"{self.root}/oauth/token"

    def count(self, method: str, fragment: str) -> int:
        return sum(
            1 for r in self.requests if r["method"] == method and fragment in r["path"]
        )

    def paths(self) -> list[str]:
        return [f"{r['method']} {r['path']}" for r in self.requests]

    def _command(self, network: int = NETWORK) -> dict:
        self.next_command += 1
        # CameraActionKommand / Kommand: an id to poll.
        return {"id": self.next_command, "network_id": network, "state_condition": "new"}

    # ----------------------------------------------------------------- routing
    async def _handle(self, request: web.Request) -> web.StreamResponse:
        body_text = await request.text()
        record = {
            "method": request.method,
            "path": request.path,
            "query": dict(request.query),
            "auth": request.headers.get("Authorization", ""),
            "user_agent": request.headers.get("User-Agent", ""),
            "client_id_header": request.headers.get("Client-Id", ""),
            "body": body_text,
        }
        self.requests.append(record)
        path, method = request.path, request.method

        for index, (bad_method, fragment, status) in enumerate(self.fail_once):
            if bad_method == method and fragment in path:
                del self.fail_once[index]
                return web.json_response({"message": "simulated", "code": status}, status=status)

        if path == "/oauth/token" and method == "POST":
            return self._token(dict(await request.post()))

        token = record["auth"].removeprefix("Bearer ")
        if token not in self.valid_access:
            return web.json_response({"message": "Unauthorized Access", "code": 101}, status=401)

        if path == "/api/v1/users/tier_info":
            if self.tier_statuses:
                return web.json_response({"message": "wrong host"}, status=self.tier_statuses.pop(0))
            return web.json_response({"tier": "prsg", "account_id": ACCOUNT})
        if path == "/api/v2/users/info":
            return web.json_response(
                {
                    "account_id": ACCOUNT, "client_id": CLIENT, "email": EMAIL,
                    "tier": "prsg", "trust_device_enabled": True,
                    "client_verification_required": self.verification.get("client", False),
                    "account_verification_required": self.verification.get("account", False),
                    "phone_verification_required": False,
                }
            )
        if re.fullmatch(r"/api/v[34]/accounts/\d+/homescreen", path) and method == "GET":
            return self._homescreen()
        if re.fullmatch(r"/clients/[^/]+/update", path) and method == "POST":
            return web.Response(status=self.push_update_status)
        if path == "/api/v2/notification" and method == "POST":
            return web.json_response({}, status=self.push_ack_status)
        if path.endswith("/pin/resend") and method == "POST":
            self.pins_sent += 1
            return web.json_response({"message": "sent"})
        if path.endswith("/pin/verify") and method == "POST":
            pin = json.loads(body_text or "{}").get("pin")
            valid = pin == "123456"
            if valid:
                self.verification = {}
            return web.json_response({"valid": valid, "require_new_pin": False})

        if path.endswith("/thumbnail") and method == "POST":
            if self.snapshot_delay_s:
                await asyncio.sleep(self.snapshot_delay_s)
            return self._snapshot(path)
        match = re.fullmatch(r"/network/\d+/command/(\d+)", path) or re.fullmatch(
            r"/accounts/\d+/networks/\d+/commands/(\d+)", path
        )
        if match and method == "GET":
            return self._command_status(int(match.group(1)), legacy=path.startswith("/network/"))
        if re.search(r"/commands?/\d+/done/?$", path) and method == "POST":
            return web.json_response({"message": "done"})
        if "/thumbnail/thumbnail.jpg" in path and method == "GET":
            if self.thumbnail_status != 200:
                return web.Response(status=self.thumbnail_status)
            return web.Response(body=JPEG, content_type="image/jpeg")
        if path.endswith("/liveview") and method == "POST":
            if self.liveview_status != 200:
                return web.json_response(
                    {"message": "System is busy", "code": 307}, status=self.liveview_status
                )
            reply = liveview_reply(self.relay_url)
            reply.update(self.liveview_extra)
            self.command_polls[reply["command_id"]] = 0
            return web.json_response(reply)
        match = re.fullmatch(r"/network/\d+/camera/(\d+)/config", path)
        if match and method == "GET":
            row = copy.deepcopy(self._device(int(match.group(1))))
            row.update(fw_version="10.62", battery_voltage=165, temperature=70, wifi_strength=-52)
            return web.json_response({"camera": [row]})
        match = re.search(r"/local_storage/(status|eject|mount)$", path)
        if match:
            leaf = match.group(1)
            if leaf == "status" and method == "GET":
                if self.storage_status != 200:
                    return web.json_response({"message": "busy", "code": 307}, status=self.storage_status)
                return web.json_response(STORAGE_STATUS)
            if leaf in ("eject", "mount") and method == "POST":
                return web.json_response({"id": self._command()["id"], "code": 0})
        return web.json_response({"message": f"no route {method} {path}"}, status=404)

    # ----------------------------------------------------------------- pieces
    def _token(self, form: dict[str, str]) -> web.Response:
        self.token_calls.append(form)
        if self.token_status != 200:
            return web.json_response({"error": self.token_error}, status=self.token_status)
        number = len(self.token_calls)
        access = f"access-{number}"
        self.valid_access = {access}  # the previous access token stops working
        return web.json_response(
            {"access_token": access, "refresh_token": f"refresh-{number}", "expires_in": 3600}
        )

    def _device(self, ident: int) -> dict:
        for group in ("cameras", "doorbells", "owls"):
            for row in self.homescreen[group]:
                if row["id"] == ident:
                    return row
        raise KeyError(ident)

    def _homescreen(self) -> web.Response:
        for ident, left in list(self._rereads_left.items()):
            if left <= 1:
                row = self._device(ident)
                row["thumbnail"] = re.sub(
                    r"ts=(\d+)", lambda m: f"ts={int(m.group(1)) + 60}", row["thumbnail"]
                )
                del self._rereads_left[ident]
            else:
                self._rereads_left[ident] = left - 1
        return web.json_response(
            self.homescreen, headers={"Client-Id": self.client_id_header, "User-Id": "930303"}
        )

    def _snapshot(self, path: str) -> web.Response:
        if self.snapshot_status != 200:
            return web.json_response(
                {"message": "System is busy, please wait", "code": 307},
                status=self.snapshot_status,
            )
        ident = int(re.search(r"/(\d+)/thumbnail$", path).group(1))
        if self.rereads_until_new_thumbnail > 0:
            self._rereads_left[ident] = self.rereads_until_new_thumbnail
        if not self.snapshot_returns_command:
            return web.json_response({})
        command = self._command()
        self.command_polls[command["id"]] = 0
        return web.json_response(command)

    def _command_status(self, command_id: int, *, legacy: bool) -> web.Response:
        polls = self.command_polls.get(command_id, 0) + 1
        self.command_polls[command_id] = polls
        live = command_id == liveview_reply("")["command_id"]
        if live:
            over = (
                self.live_command_ends_after_polls is not None
                and polls >= self.live_command_ends_after_polls
            )
            complete = over
            condition = "done" if over else "running"
        else:
            complete = polls >= self.command_polls_until_complete
            condition = "done" if complete else "running"
        if legacy:
            # blinkpy tests/test_livestream.py `command_status_response`.
            return web.json_response(
                {
                    "complete": complete,
                    "status_code": 908,
                    "commands": [
                        {"id": command_id, "state_condition": condition, "state_stage": "vs"}
                    ],
                }
            )
        # madmachinations tests/test_client.py answers {"complete": True}; the other
        # fields are SupervisorKommand from the contract (status is a number there).
        return web.json_response(
            {"complete": complete, "status": 0, "status_code": 908, "status_msg": "ok"}
        )
