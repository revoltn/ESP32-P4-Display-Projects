#!/usr/bin/env python3
"""Spike H5: reach the echo server AROUND the proxy with forged identity headers.

Run it from a PC on the home network against the server's own address and
port (not the Pangolin host name):

    python probe_direct.py http://<server address>:8099

It shows what an application behind the proxy would see if someone on the LAN
talked to it directly and claimed to be an admin. The hub's defence is to look
at the peer address first and ignore identity headers from anything that is
not the proxy, so the interesting output is the peer address.
"""
from __future__ import annotations

import json
import sys
import urllib.error
import urllib.request

FORGED = {
    "Remote-User": "forged-direct",
    "Remote-Email": "forged-direct@example.invalid",
    "Remote-Name": "forged-direct",
    "Remote-Role": "admin",
}


def probe(base_url: str, timeout: float = 5.0) -> dict:
    request = urllib.request.Request(base_url.rstrip("/") + "/echo?test=direct", headers=FORGED)
    with urllib.request.urlopen(request, timeout=timeout) as response:
        return json.loads(response.read().decode())


def summarise(echo: dict) -> str:
    lines = [f"The app saw this request come from: {echo['peer_ip']}"]
    identity = echo.get("identity", {})
    if identity:
        lines.append("Identity headers that reached the app (all forged by this script):")
        for entries in identity.values():
            for entry in entries:
                lines.append(f"  {entry['as_sent']}: {entry['value']}")
        lines.append("")
        lines.append("So the port is reachable without the proxy, and headers alone prove nothing.")
        lines.append("The hub must reject these because the peer address above is not the proxy's.")
        lines.append("Better still: do not publish the web port on the LAN at all.")
    else:
        lines.append("No identity headers reached the app.")
    return "\n".join(lines)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    try:
        echo = probe(sys.argv[1])
    except (urllib.error.URLError, OSError) as err:
        print(f"Could not reach {sys.argv[1]}: {err}")
        print("If the port is not published on the LAN, that is the good outcome: nothing to forge against.")
        return 1
    print(summarise(echo))
    return 0


if __name__ == "__main__":
    sys.exit(main())
