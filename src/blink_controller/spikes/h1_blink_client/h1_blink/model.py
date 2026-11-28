"""Library-neutral view of Blink's home-screen document.

Both candidate libraries are asked for the raw home-screen JSON and this module
reads it, so that "which status fields are present" is judged the same way for
both. What each library's own object model exposes is recorded separately by the
backends (`Home.library_view`).

Field names come from three sources that do not fully agree, so several are
looked up under more than one name:
  - the decompiled-app contract (homebridge-blink-cameras-new-api,
    docs/api-contract/blink-59.2-29823413.json: HomeScreen, CamerasV3,
    DoorbellsV3, OwlsV3, SyncModulesV3, NetworksV3);
  - blinkpy 0.25.9 (camera.py extract_config_info, sync_module.py);
  - madmachinations' client (client.py discover).
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

KINDS = {"cameras": "camera", "doorbells": "doorbell", "owls": "owl"}
ALIAS_PREFIX = {"camera": "cam", "doorbell": "bell", "owl": "mini"}


def _first(row: dict, *paths: str) -> Any:
    """First non-empty value among dotted paths such as 'signals.wifi'."""
    for path in paths:
        value: Any = row
        for part in path.split("."):
            value = value.get(part) if isinstance(value, dict) else None
        if value is not None and value != "":
            return value
    return None


# Status fields the UI wants (code study 3.6), with every raw name seen for them.
CAMERA_STATUS_FIELDS: dict[str, tuple[str, ...]] = {
    "name": ("name",),
    "serial": ("serial",),
    "type": ("type",),
    "firmware": ("fw_version",),
    "status": ("status",),
    "motion_enabled": ("enabled",),
    "battery_state": ("battery_state", "battery"),
    "battery_voltage": ("battery_voltage",),
    "battery_level": ("signals.battery",),
    "wifi_signal": ("signals.wifi", "wifi_strength"),
    "sync_link_signal": ("signals.lfr", "lfr_strength"),
    "temperature": ("signals.temp", "temperature", "temp"),
    "thumbnail": ("thumbnail",),
    "updated_at": ("updated_at",),
}
SYNC_MODULE_STATUS_FIELDS: dict[str, tuple[str, ...]] = {
    "name": ("name",),
    "serial": ("serial",),
    "type": ("type", "subtype"),
    "firmware": ("fw_version",),
    "status": ("status",),
    "last_heartbeat": ("last_hb",),
    "wifi_signal": ("wifi_strength",),
    "local_storage_enabled": ("local_storage_enabled", "is_local_storage_enabled"),
    "local_storage_compatible": ("local_storage_compatible", "is_local_storage_compatible"),
    "local_storage_status": ("local_storage_status",),
    "updated_at": ("updated_at",),
}
NETWORK_STATUS_FIELDS: dict[str, tuple[str, ...]] = {
    "name": ("name",),
    "armed": ("armed",),
    "time_zone": ("time_zone",),
}


def status_fields(row: dict, spec: dict[str, tuple[str, ...]]) -> dict[str, Any]:
    return {label: _first(row, *paths) for label, paths in spec.items()}


def present_and_missing(fields: dict[str, Any]) -> tuple[list[str], list[str]]:
    present = [name for name, value in fields.items() if value is not None]
    missing = [name for name, value in fields.items() if value is None]
    return present, missing


@dataclass(frozen=True)
class Network:
    id: int
    name: str
    armed: bool | None
    fields: dict[str, Any]
    alias: str = ""


@dataclass(frozen=True)
class SyncModule:
    id: int
    network_id: int
    name: str
    fields: dict[str, Any]
    raw: dict = field(repr=False, default_factory=dict)
    alias: str = ""


@dataclass(frozen=True)
class Camera:
    id: int
    network_id: int
    kind: str  # "camera" | "doorbell" | "owl"
    name: str
    serial: str = field(repr=False, default="")
    type: str | None = None
    online: bool = True
    thumbnail: str | None = None
    fields: dict[str, Any] = field(default_factory=dict)
    raw: dict = field(repr=False, default_factory=dict)
    alias: str = ""

    @property
    def key(self) -> str:
        return f"{self.network_id}_{self.kind}_{self.id}"


@dataclass
class Home:
    networks: list[Network]
    sync_modules: list[SyncModule]
    cameras: list[Camera]
    raw: dict = field(repr=False, default_factory=dict)
    # What the library's own object model exposes for each device, by Camera.key.
    # Values only say which attributes exist, never their content.
    library_view: dict[str, list[str]] = field(default_factory=dict)
    endpoint: str = ""  # e.g. "homescreen v3"

    def camera(self, selector: str) -> Camera:
        wanted = selector.strip()
        exact = [c for c in self.cameras if wanted in (c.alias, c.key)]
        if not exact:
            exact = [c for c in self.cameras if c.name.casefold() == wanted.casefold()]
        if len(exact) != 1:
            known = ", ".join(c.alias for c in self.cameras) or "none"
            raise LookupError(
                f"camera '{wanted}' not found or ambiguous; use one of the aliases: {known}"
            )
        return exact[0]

    def sync_module(self, selector: str | None) -> SyncModule:
        if selector is None:
            if len(self.sync_modules) == 1:
                return self.sync_modules[0]
            known = ", ".join(m.alias for m in self.sync_modules) or "none"
            raise LookupError(f"choose a sync module with --sync-module; known: {known}")
        wanted = selector.strip()
        exact = [
            m
            for m in self.sync_modules
            if wanted == m.alias or wanted.casefold() == m.name.casefold()
        ]
        if len(exact) != 1:
            known = ", ".join(m.alias for m in self.sync_modules) or "none"
            raise LookupError(f"sync module '{wanted}' not found or ambiguous; known: {known}")
        return exact[0]


def _as_int(value: Any) -> int:
    text = str(value)
    if not text.isascii() or not text.isdigit() or len(text) > 20:
        raise ValueError("identifier is not a plain number")
    return int(text)


def parse_home(raw: dict, *, endpoint: str = "") -> Home:
    """Read a home-screen document. Rows without a usable id are skipped, not guessed."""
    if not isinstance(raw, dict):
        raise ValueError("home-screen reply is not a JSON object")

    networks: list[Network] = []
    for row in raw.get("networks") or []:
        try:
            ident = _as_int(row["id"])
        except (KeyError, TypeError, ValueError):
            continue
        armed = row.get("armed") if isinstance(row.get("armed"), bool) else None
        networks.append(
            Network(
                ident,
                str(row.get("name", "")),
                armed,
                status_fields(row, NETWORK_STATUS_FIELDS),
            )
        )

    modules: list[SyncModule] = []
    for row in raw.get("sync_modules") or []:
        try:
            ident, network = _as_int(row["id"]), _as_int(row["network_id"])
        except (KeyError, TypeError, ValueError):
            continue
        modules.append(
            SyncModule(
                ident,
                network,
                str(row.get("name", "")),
                status_fields(row, SYNC_MODULE_STATUS_FIELDS),
                raw=row,
            )
        )

    cameras: list[Camera] = []
    for group, kind in KINDS.items():
        for row in raw.get(group) or []:
            try:
                ident, network = _as_int(row["id"]), _as_int(row["network_id"])
            except (KeyError, TypeError, ValueError):
                continue
            thumbnail = row.get("thumbnail")
            cameras.append(
                Camera(
                    id=ident,
                    network_id=network,
                    kind=kind,
                    name=str(row.get("name", "")),
                    serial=str(row.get("serial") or ""),
                    type=str(row["type"]) if row.get("type") else None,
                    # Same reading as madmachinations: only an explicit "offline" is offline.
                    online=row.get("status") != "offline",
                    thumbnail=None if thumbnail in (None, "", 0, "0") else str(thumbnail),
                    fields=status_fields(row, CAMERA_STATUS_FIELDS),
                    raw=row,
                )
            )

    networks.sort(key=lambda n: n.id)
    modules.sort(key=lambda m: m.id)
    cameras.sort(key=lambda c: (list(ALIAS_PREFIX).index(c.kind), c.id))
    return Home(networks, modules, cameras, raw=raw, endpoint=endpoint)
