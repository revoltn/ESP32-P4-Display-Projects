"""Running the two listeners in one process (technical approach 5.1).

- device listener: published on the LAN, authenticated by device key;
- web listener: published only to the reverse proxy, authenticated by its identity headers.

They share one ``Hub`` and one event loop. ``proxy_headers`` is off on both: the hub must see the
real peer address, because that address is what the web listener's trust check is about.
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
from typing import Iterator

import uvicorn

from .api_device import create_device_app
from .api_web import create_web_app
from .hub import Hub

log = logging.getLogger(__name__)


class _Server(uvicorn.Server):
    """uvicorn's server without its own signal handling; two servers share the process."""

    @contextlib.contextmanager
    def capture_signals(self) -> Iterator[None]:
        yield


class HubServers:
    def __init__(self, hub: Hub) -> None:
        self.hub = hub
        s = hub.settings
        common = dict(
            log_config=None, log_level=s.log_level.lower(), access_log=False, proxy_headers=False,
            server_header=False, lifespan="off", timeout_graceful_shutdown=5,
        )
        self.device = _Server(uvicorn.Config(
            create_device_app(hub), host=s.device_host, port=s.device_port, timeout_keep_alive=30, **common))
        self.web = _Server(uvicorn.Config(
            create_web_app(hub), host=s.web_host, port=s.web_port, timeout_keep_alive=65, **common))
        self._tasks: list[asyncio.Task] = []

    async def start(self) -> None:
        """Start the hub, then both listeners; returns when both accept connections."""
        await self.hub.start()
        self._tasks = [
            asyncio.create_task(self.device.serve(), name="device-listener"),
            asyncio.create_task(self.web.serve(), name="web-listener"),
        ]
        while not (self.device.started and self.web.started):
            for task in self._tasks:
                if task.done():
                    await self.stop()
                    raise RuntimeError("a listener could not start (is the port in use?)") from task.exception()
            await asyncio.sleep(0.02)
        log.info("device listener on port %d, web listener on port %d", self.device_port, self.web_port)

    @staticmethod
    def _port(server: uvicorn.Server) -> int:
        return server.servers[0].sockets[0].getsockname()[1]

    @property
    def device_port(self) -> int:
        return self._port(self.device)

    @property
    def web_port(self) -> int:
        return self._port(self.web)

    def request_stop(self) -> None:
        self.device.should_exit = True
        self.web.should_exit = True

    async def wait(self) -> None:
        await asyncio.gather(*self._tasks, return_exceptions=True)

    async def stop(self) -> None:
        self.request_stop()
        await asyncio.gather(*self._tasks, return_exceptions=True)
        self._tasks = []
        await self.hub.stop()
