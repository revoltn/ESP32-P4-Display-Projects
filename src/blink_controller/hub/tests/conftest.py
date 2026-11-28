"""Shared fixtures: a fake card built once per session, and a hub running on real local ports."""

from __future__ import annotations

import asyncio
import hashlib
import json
import sys
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

import httpx
import pytest
import pytest_asyncio

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import make_fake_card  # noqa: E402
from display_protocol import HubLink, upload_clip  # noqa: E402
from sim_display import Faults, run_pass  # noqa: E402

from blink_hub.api_web import create_web_app  # noqa: E402
from blink_hub.hub import Hub  # noqa: E402
from blink_hub.server import HubServers  # noqa: E402
from blink_hub.settings import Settings  # noqa: E402

DEVICE_ID = "display-1"
DEVICE_KEY = "test-key-for-display-1"
VOLUME = "TEST-0001"
PROXY = "172.20.0.5"
BREAK_GLASS = "break-glass-token-for-tests"


@dataclass
class Card:
    root: Path  # the folder holding blink/
    manifest: dict[str, Any]

    @property
    def uploads(self) -> list[dict[str, Any]]:
        return [c for c in self.manifest["clips"] if c["expect"] == "upload"]

    def file(self, rel: str) -> Path:
        return self.root / rel

    def find(self, needle: str) -> dict[str, Any]:
        matches = [c for c in self.uploads if needle in c["path"]]
        assert len(matches) == 1, f"{needle!r} matched {len(matches)} clips"
        return matches[0]


@pytest.fixture(scope="session")
def card(tmp_path_factory) -> Card:
    out = tmp_path_factory.mktemp("card")
    manifest = make_fake_card.build(
        out, end_date=datetime.now(timezone.utc).date(), layout="both", ffmpeg="ffmpeg", serial=VOLUME, quiet=True
    )
    return Card(root=out / "volume", manifest=manifest)


def make_settings(tmp_path: Path, **overrides: Any) -> Settings:
    values: dict[str, Any] = dict(
        share_dir=tmp_path / "share",
        data_dir=tmp_path / "data",
        device_host="127.0.0.1",
        device_port=0,
        web_host="127.0.0.1",
        web_port=0,
        device_keys=f"{DEVICE_ID}:{DEVICE_KEY}",
        break_glass_token="",
        trusted_proxies="",
        web_dist="",
        blink_enabled=False,
        config_poll_s=0.1,
        retention_interval_s=1e9,
        log_level="WARNING",
    )
    values.update(overrides)
    return Settings(**values)


@pytest.fixture
def settings(tmp_path) -> Settings:
    return make_settings(tmp_path)


@dataclass
class Running:
    hub: Hub
    servers: HubServers
    tmp_path: Path

    @property
    def device_url(self) -> str:
        return f"http://127.0.0.1:{self.servers.device_port}"

    @property
    def web_url(self) -> str:
        return f"http://127.0.0.1:{self.servers.web_port}"

    @property
    def share(self) -> Path:
        return self.hub.settings.share_dir

    def link(self, key: str = DEVICE_KEY, device_id: str = DEVICE_ID) -> HubLink:
        return HubLink(self.device_url, device_id, key, timeout=20)

    def device_client(self, **headers: str) -> httpx.AsyncClient:
        base = {"X-Device-Id": DEVICE_ID, "X-Api-Key": DEVICE_KEY}
        base.update(headers)
        return httpx.AsyncClient(base_url=self.device_url, headers=base, timeout=20)

    def web_client(self, role: str | None = "admin", user: str | None = "kim", peer: str = PROXY, **headers: str) -> httpx.AsyncClient:
        """A browser as the hub sees it: through the proxy at ``peer``, with the identity headers."""
        hdrs: dict[str, str] = {}
        if user:
            hdrs["Remote-User"] = user
        if role:
            hdrs["Remote-Role"] = role
        hdrs.update(headers)
        transport = httpx.ASGITransport(app=create_web_app(self.hub), client=(peer, 40000))
        return httpx.AsyncClient(transport=transport, base_url="http://hub.test", headers=hdrs, timeout=20)

    def trust_proxy(self, *networks: str) -> None:
        self.hub.config.patch({"webapp": {"trusted_proxies": list(networks or (f"{PROXY}/32",))}}, if_match=None, actor="test")

    async def upload(self, card: Card, needle: str, volume: str = VOLUME):
        clip = card.find(needle)
        outcome = await asyncio.to_thread(upload_clip, self.link(), volume, clip["path"], card.file(clip["path"]))
        return clip, outcome

    async def sim(self, card: Card, **kwargs: Any):
        args: dict[str, Any] = dict(settle=0.0, faults=Faults(), listen=0.5, heartbeat=30.0, limit=None,
                                    tiles_dir=None, reset_reason="power_on", log=lambda text: None)
        args.update(kwargs)
        summary = await asyncio.to_thread(run_pass, self.link(), card.root, VOLUME, **args)
        await self.hub.pipeline.drain(timeout=120)
        return summary

    def clip_files(self) -> list[Path]:
        return sorted(self.share.joinpath("clips").rglob("*.mp4"))

    def part_files(self) -> list[Path]:
        return sorted(self.share.joinpath("incoming").glob("*.part"))


@pytest_asyncio.fixture
async def running(tmp_path, settings):
    servers = HubServers(Hub(settings))
    await servers.start()
    try:
        yield Running(hub=servers.hub, servers=servers, tmp_path=tmp_path)
    finally:
        await servers.stop()


@pytest_asyncio.fixture
async def make_running(tmp_path, settings):
    """A factory for a hub with parts injected (``detector=``, ``notify_send=``, ``blink=``); everything it starts is stopped."""
    started: list[HubServers] = []

    async def make(**hub_kwargs: Any) -> Running:
        servers = HubServers(Hub(settings, **hub_kwargs))
        await servers.start()
        started.append(servers)
        return Running(hub=servers.hub, servers=servers, tmp_path=tmp_path)

    try:
        yield make
    finally:
        for servers in started:
            await servers.stop()


def sha256_of(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read_json(path: Path) -> Any:
    return json.loads(path.read_text(encoding="utf-8"))
