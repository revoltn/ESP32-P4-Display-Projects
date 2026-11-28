"""blink-hub: the server side of blink_controller.

Receives motion clips from the display (which is the Sync Module 2's USB drive), files them on the
share, extracts stills, records events and serves two HTTP surfaces: the device API on the LAN and
the web API behind the reverse proxy. See ../README.md and ../../docs/technical_approach_v01.md.
"""

from importlib import metadata

try:
    __version__ = metadata.version("blink-hub")
except metadata.PackageNotFoundError:  # running from a source tree that was never installed
    __version__ = "0.0.0+source"

API_PREFIX = "/api/v1"
