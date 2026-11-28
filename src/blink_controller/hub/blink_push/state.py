"""The child's private state: Firebase installation, Android and FCM credentials, recent push ids.

One JSON file in a folder only the hub's user can open (folder 0700, file 0600), written atomically. It
holds credentials, so it lives in the hub's private data folder, never in the share or in git, and
nothing in it is ever logged.
"""

from __future__ import annotations

import json
import logging
import os
from pathlib import Path

log = logging.getLogger(__name__)


class StateStore:
    def __init__(self, folder: Path, name: str = "state.json") -> None:
        self.folder = folder
        self.path = folder / name

    def load(self) -> dict:
        try:
            value = json.loads(self.path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            return {}
        except (OSError, ValueError):
            log.warning("push state file is unreadable; starting from nothing")
            return {}
        return value if isinstance(value, dict) else {}

    def save(self, value: dict) -> None:
        self.folder.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(self.folder, 0o700)
        except OSError:
            pass
        tmp = self.path.with_name(f".{self.path.name}.tmp")
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as out:
            json.dump(value, out, sort_keys=True)
        os.replace(tmp, self.path)

    def delete(self) -> None:
        self.path.unlink(missing_ok=True)
