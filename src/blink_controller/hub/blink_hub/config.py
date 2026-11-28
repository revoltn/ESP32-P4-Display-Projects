"""The configuration document on the share, its history, and the private secrets file.

- ``<share>/config/config.json`` is the document; ``config_models.ConfigDoc`` is its schema.
- ETag = hash of the canonical JSON. Every accepted save gets the next ``version`` number and a
  copy in ``config/history/config-NNNNNN.json`` (FR-CFG-03).
- Changes arrive as JSON merge patches (RFC 7396) with ``If-Match``; a stale ETag is a conflict.
- A hand edit on the NAS is picked up by polling the file. A valid edit becomes the next version;
  an invalid one is reported and the last good version stays in force (FR-CFG-04). The reason is
  also written to ``config/config.error.txt`` so the person editing can see it.
- Secrets live in ``<data>/secrets.json`` and are referenced by name (FR-CFG-05).
"""

from __future__ import annotations

import copy
import hashlib
import json
import logging
import os
import re
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable

from pydantic import ValidationError

from . import sm2
from .config_models import CameraCfg, ConfigDoc, EspDeviceCfg, dump

log = logging.getLogger(__name__)

_HISTORY_RE = re.compile(r"^config-(\d{6,})\.json$")


class ConfigInvalid(ValueError):
    """The document or patch does not satisfy the schema. ``errors`` is a list for the client."""

    def __init__(self, errors: list[dict[str, Any]]) -> None:
        super().__init__("; ".join(f"{e['loc']}: {e['msg']}" for e in errors) or "invalid configuration")
        self.errors = errors


class ConfigConflict(Exception):
    """``If-Match`` did not name the current version."""

    def __init__(self, current_etag: str) -> None:
        super().__init__("configuration changed since it was read")
        self.current_etag = current_etag


def merge_patch(target: Any, patch: Any) -> Any:
    """RFC 7396: objects merge key by key, ``null`` deletes, anything else replaces."""
    if not isinstance(patch, dict):
        return copy.deepcopy(patch)
    result = copy.deepcopy(target) if isinstance(target, dict) else {}
    for key, value in patch.items():
        if value is None:
            result.pop(key, None)
        else:
            result[key] = merge_patch(result.get(key), value)
    return result


def canonical_json(data: Any) -> bytes:
    return json.dumps(data, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")


def etag_of(data: Any) -> str:
    return hashlib.sha256(canonical_json(data)).hexdigest()[:16]


def _errors_from(exc: ValidationError) -> list[dict[str, Any]]:
    return [
        {"loc": ".".join(str(p) for p in err["loc"]) or "(document)", "msg": err["msg"], "type": err["type"]}
        for err in exc.errors(include_url=False, include_context=False, include_input=False)
    ]


def validate(data: Any) -> ConfigDoc:
    if not isinstance(data, dict):
        raise ConfigInvalid([{"loc": "(document)", "msg": "must be a JSON object", "type": "type_error"}])
    try:
        return ConfigDoc.model_validate(data)
    except ValidationError as exc:
        raise ConfigInvalid(_errors_from(exc)) from None


def atomic_write(path: Path, data: bytes, *, private: bool = False) -> None:
    """Write beside the target, flush to disk, then rename over it."""
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, "O_BINARY", 0)
    fd = os.open(tmp, flags, 0o600 if private else 0o664)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
            fh.flush()
            os.fsync(fh.fileno())
        for attempt in range(5):
            try:
                os.replace(tmp, path)
                break
            except PermissionError:  # Windows: someone has the file open; give them a moment
                if attempt == 4:
                    raise
                time.sleep(0.05 * (attempt + 1))
    finally:
        try:
            tmp.unlink()
        except FileNotFoundError:
            pass


@dataclass(frozen=True)
class ConfigSnapshot:
    doc: ConfigDoc
    data: dict[str, Any]
    etag: str

    @property
    def version(self) -> int:
        return self.doc.version


@dataclass
class Rejection:
    at: float
    source: str  # "hand_edit" or "startup"
    errors: list[dict[str, Any]]

    def as_dict(self) -> dict[str, Any]:
        return {"at": self.at, "source": self.source, "errors": self.errors}


ChangeListener = Callable[[ConfigSnapshot, str], None]
RejectListener = Callable[[Rejection], None]


class ConfigStore:
    def __init__(self, config_dir: Path, *, default_timezone: str, history_keep: int = 50) -> None:
        self.dir = config_dir
        self.path = config_dir / "config.json"
        self.history_dir = config_dir / "history"
        self.error_path = config_dir / "config.error.txt"
        self._default_timezone = default_timezone
        self._history_keep = history_keep
        self._lock = threading.RLock()
        self._snap: ConfigSnapshot | None = None
        self._disk_sig: tuple[int, int] | None = None
        self.rejection: Rejection | None = None
        self.on_change: list[ChangeListener] = []
        self.on_reject: list[RejectListener] = []

    # ---- reading ------------------------------------------------------------------------------

    @property
    def snapshot(self) -> ConfigSnapshot:
        if self._snap is None:
            raise RuntimeError("configuration is not loaded")
        return self._snap

    @property
    def doc(self) -> ConfigDoc:
        return self.snapshot.doc

    @property
    def etag(self) -> str:
        return self.snapshot.etag

    # ---- start-up -----------------------------------------------------------------------------

    def load(self) -> None:
        """Read config.json, or create it; fall back to the newest good history file."""
        with self._lock:
            self.history_dir.mkdir(parents=True, exist_ok=True)
            errors: list[dict[str, Any]] | None = None
            if self.path.exists():
                try:
                    doc = validate(self._read_json(self.path))
                except ConfigInvalid as exc:
                    errors = exc.errors
                else:
                    prior = self._newest_valid_history()
                    self._disk_sig = self._signature()
                    if prior is None:
                        self._adopt(doc)
                        self._write_history()
                    else:
                        # Start from the last version the hub saved; if the file differs it was
                        # edited while the hub was stopped and becomes the next version.
                        self._adopt(prior)
                        self._commit(dump(doc), "hand edit (hub was stopped)")
                    self._clear_rejection()
                    return

            fallback = self._newest_valid_history()
            if errors is None:
                # No file at all: restore the last version, or start with the defaults.
                if fallback is None:
                    data = dump(ConfigDoc())
                    data["system"]["timezone"] = self._default_timezone
                    fallback = validate(data)
                self._adopt(fallback)
                self._write_current()
                self._write_history()
                log.info("config: wrote %s (version %d)", self.path, fallback.version)
                return

            # The file is there but invalid: leave it alone, run on the last good version.
            if fallback is None:
                data = dump(ConfigDoc())
                data["system"]["timezone"] = self._default_timezone
                fallback = validate(data)
            self._adopt(fallback)
            self._disk_sig = self._signature()
            self._reject("startup", errors)

    # ---- saving -------------------------------------------------------------------------------

    def patch(self, patch: Any, *, if_match: str | None, actor: str) -> ConfigSnapshot:
        """Apply a merge patch. ``if_match`` None skips the conflict check (internal callers)."""
        if not isinstance(patch, dict):
            raise ConfigInvalid([{"loc": "(patch)", "msg": "a merge patch must be a JSON object", "type": "type_error"}])
        with self._lock:
            current = self.snapshot
            if if_match is not None and if_match != current.etag:
                raise ConfigConflict(current.etag)
            merged = merge_patch(current.data, patch)
            return self._commit(merged, actor)

    def replace(self, data: Any, *, if_match: str | None, actor: str) -> ConfigSnapshot:
        with self._lock:
            current = self.snapshot
            if if_match is not None and if_match != current.etag:
                raise ConfigConflict(current.etag)
            return self._commit(data, actor)

    def rollback(self, version: int, *, actor: str) -> ConfigSnapshot:
        with self._lock:
            path = self._history_path(version)
            if not path.exists():
                raise KeyError(version)
            return self._commit(self._read_json(path), f"{actor} (rollback to {version})")

    def _commit(self, data: Any, actor: str) -> ConfigSnapshot:
        if isinstance(data, dict):
            data = dict(data)
            data["version"] = self._next_version()
        doc = validate(data)
        current = self._snap
        if current is not None and _without_version(dump(doc)) == _without_version(current.data):
            return current  # nothing changed; no new version
        self._adopt(doc)
        self._write_current()
        self._write_history()
        self._clear_rejection()
        snap = self.snapshot
        log.info("config: version %d saved by %s (etag %s)", snap.version, actor, snap.etag)
        self._notify_change(actor)
        return snap

    # ---- helpers used by other modules ----------------------------------------------------------

    def ensure_device(self, device_id: str, name: str | None = None) -> None:
        """Make sure a display has an ``esp_devices`` entry."""
        with self._lock:
            if device_id in self.doc.esp_devices:
                return
            entry = dump_entry(EspDeviceCfg(name=name or device_id))
            self.patch({"esp_devices": {device_id: entry}}, if_match=None, actor="hub")

    def remove_device(self, device_id: str) -> None:
        with self._lock:
            if device_id in self.doc.esp_devices:
                self.patch({"esp_devices": {device_id: None}}, if_match=None, actor="hub")

    def camera_for_clip(self, raw_name: str) -> CameraCfg:
        """The camera a clip belongs to, by the name in its file name; created when unknown."""
        with self._lock:
            key = sm2.match_key(raw_name)
            wanted_id = sm2.camera_id_for(raw_name)
            cams = self.doc.system.cameras
            for cam in cams:
                if cam.blink_name and sm2.match_key(cam.blink_name) == key:
                    return cam
            for cam in cams:
                if cam.id == wanted_id or sm2.match_key(cam.name) == key:
                    return cam
            taken = {c.id for c in cams}
            new_id, n = wanted_id, 2
            while new_id in taken:
                new_id, n = f"{wanted_id[:44]}_{n}", n + 1
            order = max((c.order for c in cams), default=0) + 1
            entry = CameraCfg(id=new_id, name=raw_name[:64], blink_name=raw_name[:64], order=order)
            data = copy.deepcopy(self.snapshot.data)
            data["system"]["cameras"].append(entry.model_dump(mode="json"))
            self._commit(data, "ingest (new camera)")
            found = self.doc.camera(new_id)
            assert found is not None
            return found

    def sync_blink_cameras(self, cameras: list[Any]) -> list[str]:
        """Bring the camera list in line with Blink's (``blink_cloud.BlinkCamera`` items).

        - A camera already linked (``blink_id``) follows a rename in the Blink app: its Blink name
          changes, its name on the screens and its id (the share folder) do not.
        - An unlinked camera whose Blink name, name or id matches is linked; Blink's kind (camera or
          doorbell) is taken over once, at that moment.
        - Any other Blink camera is added, at the end, shown. Cameras that leave Blink stay (their
          clips are on the share); removing them is a person's choice on the Cameras page.

        One new version at most. Returns what changed, in plain words.
        """
        with self._lock:
            data = copy.deepcopy(self.snapshot.data)
            cams: list[dict[str, Any]] = data["system"]["cameras"]
            notes: list[str] = []
            for bc in cameras:
                if not bc.name:
                    continue
                kind = "doorbell" if bc.kind == "doorbell" else "camera"
                linked = next((c for c in cams if c.get("blink_id") == bc.key), None)
                if linked is not None:
                    if sm2.match_key(linked.get("blink_name") or "") != sm2.match_key(bc.name):
                        notes.append(f"{linked['name']} was renamed in Blink to {bc.name}; its clips still go to it")
                        linked["blink_name"] = bc.name[:64]
                    continue
                key = sm2.match_key(bc.name)
                wanted_id = sm2.camera_id_for(bc.name)
                free = [c for c in cams if not c.get("blink_id")]
                match = next((c for c in free if c.get("blink_name") and sm2.match_key(c["blink_name"]) == key), None) or next(
                    (c for c in free if not c.get("blink_name") and (c["id"] == wanted_id or sm2.match_key(c["name"]) == key)), None
                )
                if match is not None:
                    match["blink_id"] = bc.key
                    if not match.get("blink_name"):
                        match["blink_name"] = bc.name[:64]
                    if match.get("type") != kind:
                        match["type"] = kind
                        notes.append(f"{match['name']} is a {kind} in Blink")
                    continue
                taken = {c["id"] for c in cams}
                new_id, n = wanted_id, 2
                while new_id in taken:
                    new_id, n = f"{wanted_id[:44]}_{n}", n + 1
                order = max((int(c.get("order", 0)) for c in cams), default=0) + 1
                entry = CameraCfg(id=new_id, name=bc.name[:64], blink_name=bc.name[:64], blink_id=bc.key, type=kind, order=order)
                cams.append(entry.model_dump(mode="json"))
                notes.append(f"New {kind} from Blink: {bc.name}")
            if _without_version(data) != _without_version(self.snapshot.data):
                self._commit(data, "blink (camera list)")
            return notes

    # ---- history ------------------------------------------------------------------------------

    def history(self) -> list[dict[str, Any]]:
        out = []
        for version, path in self._history_files():
            try:
                stat = path.stat()
            except OSError:
                continue
            out.append({"version": version, "saved_at": stat.st_mtime, "bytes": stat.st_size,
                        "current": version == self.snapshot.version})
        return sorted(out, key=lambda item: item["version"], reverse=True)

    def history_doc(self, version: int) -> dict[str, Any]:
        path = self._history_path(version)
        if not path.exists():
            raise KeyError(version)
        return self._read_json(path)

    # ---- hand edits ---------------------------------------------------------------------------

    def check_disk(self) -> str:
        """Called on a timer. Returns what happened: unchanged | restored | accepted | rejected."""
        with self._lock:
            sig = self._signature()
            if sig == self._disk_sig:
                return "unchanged"
            if sig is None:
                log.warning("config: %s disappeared; writing the current version back", self.path)
                self._write_current()
                return "restored"
            try:
                data = self._read_json(self.path)
                doc = validate(data)
            except ConfigInvalid as exc:
                self._disk_sig = sig
                self._reject("hand_edit", exc.errors)
                return "rejected"
            self._disk_sig = sig
            if _without_version(dump(doc)) == _without_version(self.snapshot.data):
                self._clear_rejection()
                return "unchanged"
            self._commit(dump(doc), "hand edit")
            return "accepted"

    # ---- internals ----------------------------------------------------------------------------

    def _adopt(self, doc: ConfigDoc) -> None:
        data = dump(doc)
        self._snap = ConfigSnapshot(doc=doc, data=data, etag=etag_of(data))

    def _signature(self) -> tuple[int, int] | None:
        try:
            stat = self.path.stat()
        except OSError:
            return None
        return (stat.st_mtime_ns, stat.st_size)

    def _write_current(self) -> None:
        text = json.dumps(self.snapshot.data, indent=2, ensure_ascii=False) + "\n"
        atomic_write(self.path, text.encode("utf-8"))
        self._disk_sig = self._signature()

    def _history_path(self, version: int) -> Path:
        return self.history_dir / f"config-{version:06d}.json"

    def _write_history(self) -> None:
        snap = self.snapshot
        text = json.dumps(snap.data, indent=2, ensure_ascii=False) + "\n"
        atomic_write(self._history_path(snap.version), text.encode("utf-8"))
        files = self._history_files()
        for _, path in files[: max(0, len(files) - self._history_keep)]:
            try:
                path.unlink()
            except OSError:
                pass

    def _history_files(self) -> list[tuple[int, Path]]:
        out = []
        try:
            entries = list(self.history_dir.iterdir())
        except OSError:
            return []
        for path in entries:
            match = _HISTORY_RE.match(path.name)
            if match:
                out.append((int(match.group(1)), path))
        return sorted(out)

    def _newest_valid_history(self) -> ConfigDoc | None:
        for _, path in reversed(self._history_files()):
            try:
                return validate(self._read_json(path))
            except ConfigInvalid:
                continue
        return None

    def _next_version(self) -> int:
        newest = max((v for v, _ in self._history_files()), default=0)
        current = self._snap.version if self._snap is not None else 0
        return max(newest, current) + 1

    @staticmethod
    def _read_json(path: Path) -> Any:
        try:
            return json.loads(path.read_text(encoding="utf-8-sig"))
        except (OSError, ValueError) as exc:
            raise ConfigInvalid([{"loc": "(file)", "msg": f"not readable as JSON: {exc}", "type": "json_invalid"}]) from None

    def _reject(self, source: str, errors: list[dict[str, Any]]) -> None:
        self.rejection = Rejection(at=time.time(), source=source, errors=errors)
        lines = [
            "config.json was NOT accepted by the hub. The last good version stays in force",
            f"(version {self.snapshot.version}; copies are in history/).",
            "",
            *(f"  {e['loc']}: {e['msg']}" for e in errors),
            "",
            "Fix config.json and save it again; this file disappears when the edit is accepted.",
        ]
        try:
            atomic_write(self.error_path, ("\n".join(lines) + "\n").encode("utf-8"))
        except OSError:
            log.exception("config: could not write %s", self.error_path)
        log.warning("config: %s rejected: %s", source, "; ".join(f"{e['loc']}: {e['msg']}" for e in errors))
        for listener in list(self.on_reject):
            try:
                listener(self.rejection)
            except Exception:
                log.exception("config: reject listener failed")

    def _clear_rejection(self) -> None:
        self.rejection = None
        try:
            self.error_path.unlink()
        except OSError:
            pass

    def _notify_change(self, actor: str) -> None:
        snap = self.snapshot
        for listener in list(self.on_change):
            try:
                listener(snap, actor)
            except Exception:
                log.exception("config: change listener failed")


def _without_version(data: dict[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in data.items() if k != "version"}


def dump_entry(entry: EspDeviceCfg) -> dict[str, Any]:
    return entry.model_dump(mode="json", by_alias=True)


# ---- secrets ----------------------------------------------------------------------------------


class SecretsStore:
    """``<data>/secrets.json``: named secrets and the displays' keys. Never on the share."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self._lock = threading.RLock()
        self._data: dict[str, dict[str, str]] = {"secrets": {}, "device_keys": {}}

    def load(self) -> None:
        with self._lock:
            if not self.path.exists():
                return
            try:
                raw = json.loads(self.path.read_text(encoding="utf-8"))
            except (OSError, ValueError) as exc:
                raise RuntimeError(f"{self.path} is not readable: {exc}") from None
            for section in ("secrets", "device_keys"):
                values = raw.get(section, {}) if isinstance(raw, dict) else {}
                self._data[section] = {str(k): str(v) for k, v in values.items()} if isinstance(values, dict) else {}

    def _save(self) -> None:
        text = json.dumps(self._data, indent=2, sort_keys=True) + "\n"
        atomic_write(self.path, text.encode("utf-8"), private=True)
        try:
            os.chmod(self.path, 0o600)
        except OSError:
            pass

    def names(self) -> list[str]:
        with self._lock:
            return sorted(self._data["secrets"])

    def get(self, name: str) -> str | None:
        with self._lock:
            return self._data["secrets"].get(name)

    def set(self, name: str, value: str) -> None:
        with self._lock:
            self._data["secrets"][name] = value
            self._save()

    def delete(self, name: str) -> bool:
        with self._lock:
            found = self._data["secrets"].pop(name, None) is not None
            if found:
                self._save()
            return found

    def device_key(self, device_id: str) -> str | None:
        with self._lock:
            return self._data["device_keys"].get(device_id)

    def device_ids(self) -> list[str]:
        with self._lock:
            return sorted(self._data["device_keys"])

    def set_device_key(self, device_id: str, key: str) -> None:
        with self._lock:
            self._data["device_keys"][device_id] = key
            self._save()

    def delete_device_key(self, device_id: str) -> bool:
        with self._lock:
            found = self._data["device_keys"].pop(device_id, None) is not None
            if found:
                self._save()
            return found
