"""Deployment settings, read from the environment (prefix ``BLINK_HUB_``).

Only things that cannot live in ``config.json`` are here: where the share and the private data
folder are, which ports to listen on, and first-start defaults. Everything a user changes at run
time is in the config document (config.py).
"""

from __future__ import annotations

from pathlib import Path
from typing import Literal

from pydantic import Field, field_validator
from pydantic_settings import BaseSettings, SettingsConfigDict


class Settings(BaseSettings):
    model_config = SettingsConfigDict(env_prefix="BLINK_HUB_", extra="ignore")

    # Folders. In the container these are the two mounts from the technical approach (5.1).
    share_dir: Path = Path("/share")
    data_dir: Path = Path("/data")

    # Two listeners: devices on the LAN, the web app behind the reverse proxy.
    device_host: str = "0.0.0.0"
    device_port: int = 8780
    web_host: str = "0.0.0.0"
    web_port: int = 8781

    # Used only when the first config.json is created.
    default_timezone: str = "Australia/Brisbane"

    # "id:key,id:key". Seeds device keys that do not exist yet; never overwrites a stored key.
    device_keys: str = ""

    # Break-glass local admin for first setup. Empty = disabled (the normal state).
    break_glass_token: str = ""

    # Extra trusted proxy networks, added to webapp.trusted_proxies from config.json.
    trusted_proxies: str = ""

    ffmpeg: str = "ffmpeg"
    ffprobe: str = "ffprobe"

    # Folder holding the built web app (index.html + assets). Empty = API only.
    web_dist: str = ""

    log_level: str = "INFO"

    # TESTS ONLY (the web app's end-to-end tests): host names whose plain-http push endpoints the hub accepts, so a
    # fake push service on 127.0.0.1 can stand in for a browser's. Empty in every real deployment (webpush.py).
    webpush_test_hosts: str = ""

    # Refuse to start unless share_dir and data_dir are mounts of their own (folders on the server
    # mapped into the container), never the container's own filesystem. On in the Docker image.
    require_mounts: bool = False

    # The hub's Blink client (blink_cloud.py). Off = no Blink at all, as before it existed.
    blink_enabled: bool = True
    # Home-screen reads for camera status (rule B10: 60-300 s, doubled after failures).
    blink_poll_s: float = Field(default=120.0, ge=60.0, le=300.0)

    # Blink push (spike H4). Off by default. BOTH this (BLINK_HUB_PUSH=1) and system.push_events in the
    # configuration must be on: only then does the hub start the push child process and does the request
    # guard open the two push paths. push_client_id picks which Blink client id the push calls use:
    # "auto" = the home screen's Client-Id header when it has a conservative form, else the account's;
    # "header" or "account" force one of them.
    push: bool = False
    push_client_id: Literal["auto", "header", "account"] = "auto"

    # Folder holding the detector's model file (models.py). The image puts it at /app/models; without
    # the file detection is skipped and rules that need labels do not fire.
    models_dir: Path = Path("/app/models")
    detect_timeout_s: float = Field(default=30.0, gt=0)

    # Tunables with safe defaults.
    max_clip_mb: int = Field(default=512, ge=1)
    min_share_free_mb: int = Field(default=500, ge=0)
    config_history_keep: int = Field(default=50, ge=1)
    config_poll_s: float = Field(default=2.0, gt=0)
    retention_interval_s: float = Field(default=3600.0, gt=0)
    rendition_cache_mb: int = Field(default=256, ge=1)
    device_offline_after_s: float = Field(default=120.0, gt=0)
    ws_ping_s: float = Field(default=30.0, gt=0)

    @field_validator("break_glass_token")
    @classmethod
    def _token_long_enough(cls, v: str) -> str:
        if v and len(v) < 16:
            raise ValueError("BLINK_HUB_BREAK_GLASS_TOKEN must be at least 16 characters")
        return v

    # ---- derived paths -------------------------------------------------------------------

    @property
    def config_dir(self) -> Path:
        return self.share_dir / "config"

    @property
    def clips_dir(self) -> Path:
        return self.share_dir / "clips"

    @property
    def stills_dir(self) -> Path:
        return self.share_dir / "stills"

    @property
    def thumbs_dir(self) -> Path:
        return self.share_dir / "thumbs"

    @property
    def incoming_dir(self) -> Path:
        return self.share_dir / "incoming"

    @property
    def db_path(self) -> Path:
        return self.data_dir / "hub.sqlite"

    @property
    def secrets_path(self) -> Path:
        return self.data_dir / "secrets.json"

    @property
    def cache_dir(self) -> Path:
        return self.data_dir / "cache"

    @property
    def push_dir(self) -> Path:
        """The push child's private state (Google credentials); owner-only, never on the share."""
        return self.data_dir / "push"

    @property
    def apprise_dir(self) -> Path:
        return self.data_dir / "apprise"

    @property
    def firmware_dir(self) -> Path:
        return self.data_dir / "firmware"

    def parsed_device_keys(self) -> dict[str, str]:
        out: dict[str, str] = {}
        for item in self.device_keys.split(","):
            item = item.strip()
            if not item:
                continue
            dev, sep, key = item.partition(":")
            if not sep or not dev.strip() or not key.strip():
                raise ValueError("BLINK_HUB_DEVICE_KEYS must look like 'display-1:key,display-2:key'")
            out[dev.strip()] = key.strip()
        return out

    def parsed_trusted_proxies(self) -> list[str]:
        return [p.strip() for p in self.trusted_proxies.split(",") if p.strip()]
