"""Folders, aliases and result records shared by the commands.

state/   private (owner-only): token files, caps ledger, alias book. Never shared.
out/     private (owner-only): redacted JSON, pictures, video, result records and
         the report. Only H1_RESULTS.md is meant to be handed back.

Cameras are called by alias (cam-1, bell-1, ...) in every saved file, so that
neither Blink's identifiers nor the owner's camera names end up in a report.
The alias book maps the real key to the alias and stays in state/.
"""

from __future__ import annotations

import dataclasses
import json
import platform
import sys
import time
from importlib import metadata
from pathlib import Path
from typing import Any

from . import fsperm
from .model import ALIAS_PREFIX, Home
from .redact import REGISTRY, Redactor
from .tokenstore import JsonFile, TokenStore

TOOL_VERSION = "0.1.0"
RESULT_SCHEMA = 1


def stamp() -> str:
    """UTC, lower-case, with separators: sorts well and is no secret look-alike."""
    return time.strftime("%Y-%m-%d_%H-%M-%S", time.gmtime())


class Workspace:
    def __init__(self, state_dir: Path, out_dir: Path) -> None:
        self.state_dir = state_dir
        self.out_dir = out_dir
        self._aliases = JsonFile(state_dir / "aliases.json")

    def prepare(self) -> None:
        """Create both folders owner-only. A drive that cannot do that is refused
        for state/ (tokens); for out/ it is only reported."""
        fsperm.private_dir(self.state_dir)
        try:
            fsperm.private_dir(self.out_dir)
        except fsperm.InsecureStore:
            self.out_dir.mkdir(parents=True, exist_ok=True)
        (self.out_dir / "results").mkdir(parents=True, exist_ok=True)

    def token_store(self, backend: str) -> TokenStore:
        return TokenStore(self.state_dir / f"tokens.{backend}.json")

    @property
    def ledger_path(self) -> Path:
        return self.state_dir / "live_ledger.json"

    # ----------------------------------------------------------------- aliases
    def alias_map(self) -> dict[str, str]:
        return self._aliases.load()

    def key_for_alias(self, alias: str) -> str | None:
        """The camera key behind an alias seen in an earlier run, if any."""
        wanted = alias.strip()
        for key, known in self._aliases.load().items():
            if known == wanted and ":" not in key:
                return key
        return None

    def apply_aliases(self, home: Home) -> Home:
        """Give every device a stable alias; new devices get the next number."""
        book = self._aliases.load()
        changed = False

        def alias_for(key: str, prefix: str) -> str:
            nonlocal changed
            if key not in book:
                used = {value for value in book.values() if value.startswith(prefix + "-")}
                number = 1
                while f"{prefix}-{number}" in used:
                    number += 1
                book[key] = f"{prefix}-{number}"
                changed = True
            return book[key]

        cameras = [
            dataclasses.replace(c, alias=alias_for(c.key, ALIAS_PREFIX[c.kind]))
            for c in home.cameras
        ]
        modules = [
            dataclasses.replace(m, alias=alias_for(f"sm:{m.network_id}:{m.id}", "sm"))
            for m in home.sync_modules
        ]
        networks = [
            dataclasses.replace(n, alias=alias_for(f"net:{n.id}", "net")) for n in home.networks
        ]
        if changed:
            self._aliases.save(book)
        return dataclasses.replace(
            home, cameras=cameras, sync_modules=modules, networks=networks
        )

    # ------------------------------------------------------------------- files
    def out_path(self, name: str) -> Path:
        return self.out_dir / name

    def save_redacted_json(self, name: str, document: Any, *, keep_names: bool) -> Path:
        path = self.out_dir / name
        redacted = Redactor(keep_names=keep_names).document(document)
        path.write_text(json.dumps(redacted, indent=1, sort_keys=True), encoding="utf-8")
        return path

    def save_result(self, record: dict) -> Path:
        record = {
            "schema": RESULT_SCHEMA,
            "when_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "tool": environment(),
            **record,
        }
        parts = [stamp(), record.get("backend") or "local", record["step"]]
        alias = (record.get("camera") or {}).get("alias")
        if alias:
            parts.append(alias)
        path = self.out_dir / "results" / ("_".join(parts) + ".json")
        number = 1
        while path.exists():
            number += 1
            path = self.out_dir / "results" / ("_".join(parts) + f"_{number}.json")
        path.write_text(json.dumps(scrub_tree(record), indent=1), encoding="utf-8")
        return path

    def load_results(self) -> list[dict]:
        records = []
        for path in sorted((self.out_dir / "results").glob("*.json")):
            try:
                record = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            if isinstance(record, dict) and record.get("schema") == RESULT_SCHEMA:
                records.append(record)
        records.sort(key=lambda r: r.get("when_utc", ""))
        return records


def scrub_tree(node: Any) -> Any:
    """Every string of a result record passes the secret registry once more."""
    if isinstance(node, dict):
        return {str(key): scrub_tree(value) for key, value in node.items()}
    if isinstance(node, (list, tuple)):
        return [scrub_tree(item) for item in node]
    if isinstance(node, str):
        return REGISTRY.scrub(node, free_text=False)
    if isinstance(node, (int, float, bool)) or node is None:
        return node
    return REGISTRY.scrub(str(node), free_text=False)


def environment() -> dict[str, Any]:
    """What ran, without anything that names the machine or the user."""
    try:
        blinkpy_version = metadata.version("blinkpy")
    except metadata.PackageNotFoundError:
        blinkpy_version = None
    try:
        aiohttp_version = metadata.version("aiohttp")
    except metadata.PackageNotFoundError:
        aiohttp_version = None
    return {
        "h1_blink": TOOL_VERSION,
        "python": platform.python_version(),
        "os": sys.platform,
        "blinkpy": blinkpy_version,
        "aiohttp": aiohttp_version,
    }
