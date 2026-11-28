"""Where a backend keeps its Blink session between runs (rules B4 and 5.5).

One JSON file per backend inside the private state folder. It is rewritten
after every token refresh, because Blink rotates the refresh token. The file
and its folder are readable by the current user only; a save that cannot
guarantee that fails before anything is written. A password is refused outright.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Any

from . import fsperm


def default_state_dir() -> Path:
    override = os.environ.get("H1_STATE_DIR")
    return Path(override) if override else Path(__file__).resolve().parent.parent / "state"


def default_out_dir() -> Path:
    override = os.environ.get("H1_OUT_DIR")
    return Path(override) if override else Path(__file__).resolve().parent.parent / "out"


def _forbidden_key(node: Any) -> str | None:
    if isinstance(node, dict):
        for key, value in node.items():
            lowered = str(key).lower()
            if "password" in lowered or "passwd" in lowered:
                return str(key)
            found = _forbidden_key(value)
            if found:
                return found
    elif isinstance(node, list):
        for item in node:
            found = _forbidden_key(item)
            if found:
                return found
    return None


class TokenStore:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.saves = 0

    def exists(self) -> bool:
        return self.path.is_file()

    def load(self) -> dict:
        if not self.path.is_file():
            return {}
        good, _ = fsperm.owner_only(self.path)
        if not good:
            # Copied or restored with default rights: tighten before reading on.
            fsperm.restrict_to_owner(self.path)
            good, detail = fsperm.owner_only(self.path)
            if not good:
                raise fsperm.InsecureStore(f"token file is not private: {detail}")
        with self.path.open("r", encoding="utf-8") as source:
            value = json.load(source)
        if not isinstance(value, dict):
            raise ValueError("token file does not hold a JSON object")
        return value

    def save(self, state: dict) -> None:
        bad = _forbidden_key(state)
        if bad:
            raise ValueError(f"refusing to store a password (key '{bad}')")
        data = json.dumps(state, indent=1, sort_keys=True).encode("utf-8")
        fsperm.write_private(self.path, data)
        self.saves += 1

    def delete(self) -> None:
        self.path.unlink(missing_ok=True)


class JsonFile:
    """Small private JSON document (ledger, aliases). Same folder, same protection."""

    def __init__(self, path: Path) -> None:
        self.path = path

    def load(self) -> dict:
        if not self.path.is_file():
            return {}
        try:
            with self.path.open("r", encoding="utf-8") as source:
                value = json.load(source)
        except (OSError, ValueError):
            return {}
        return value if isinstance(value, dict) else {}

    def save(self, value: dict) -> None:
        fsperm.write_private(
            self.path, json.dumps(value, indent=1, sort_keys=True).encode("utf-8")
        )
