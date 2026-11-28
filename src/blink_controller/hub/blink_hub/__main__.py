"""``python -m blink_hub`` / ``blink-hub``: run the hub with its two listeners."""

from __future__ import annotations

import argparse
import asyncio
import logging
import signal
import sys

from pydantic import ValidationError

from . import __version__
from .hub import Hub
from .server import HubServers
from .settings import Settings

_HELP = """\
Runs the hub: the device listener (displays, LAN) and the web listener (reverse proxy only).
Everything is set by environment variables with the prefix BLINK_HUB_ (see README.md):

  BLINK_HUB_SHARE_DIR      the share: config/, clips/, stills/, thumbs/, incoming/  (default /share)
  BLINK_HUB_DATA_DIR       private: hub.sqlite, keys, secrets, caches               (default /data)
  BLINK_HUB_DEVICE_PORT    device listener port                                    (default 8780)
  BLINK_HUB_WEB_PORT       web listener port                                       (default 8781)
  BLINK_HUB_DEVICE_KEYS    "display-1:<key>,..." keys created at start if missing
  BLINK_HUB_DEFAULT_TIMEZONE, BLINK_HUB_TRUSTED_PROXIES, BLINK_HUB_BREAK_GLASS_TOKEN,
  BLINK_HUB_LOG_LEVEL, BLINK_HUB_FFMPEG, BLINK_HUB_FFPROBE, BLINK_HUB_WEB_DIST,
  BLINK_HUB_BLINK_ENABLED, BLINK_HUB_BLINK_POLL_S,
  BLINK_HUB_REQUIRE_MOUNTS true = refuse to start unless SHARE_DIR and DATA_DIR are mounts of their
                           own, not the container's filesystem (on in the Docker image)
"""


async def _run(settings: Settings) -> None:
    servers = HubServers(Hub(settings))

    def stop(*_: object) -> None:
        servers.request_stop()

    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            signal.signal(sig, stop)
        except (ValueError, OSError):  # not the main thread, or not available on this platform
            pass
    await servers.start()
    try:
        await servers.wait()
    finally:
        await servers.stop()


def main() -> None:
    parser = argparse.ArgumentParser(prog="blink-hub", description=_HELP, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--version", action="version", version=f"blink-hub {__version__}")
    parser.parse_args()
    try:
        settings = Settings()
    except ValidationError as exc:
        sys.exit(f"blink-hub: bad settings in the environment:\n{exc}")
    logging.basicConfig(
        level=settings.log_level.upper(),
        format="%(asctime)s %(levelname)-7s %(name)s: %(message)s",
        datefmt="%Y-%m-%d %H:%M:%S",
    )
    try:
        asyncio.run(_run(settings))
    except RuntimeError as exc:
        sys.exit(f"blink-hub: {exc}")


if __name__ == "__main__":
    main()
