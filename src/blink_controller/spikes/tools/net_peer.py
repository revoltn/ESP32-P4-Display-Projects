#!/usr/bin/env python3
"""PC side of the s1_usb_sd throughput test ("net tx" / "net rx" on the device console).

Run it on the PC, then on the device:

    net tx <this-pc-ip> 5201 60      device sends for 60 s
    net rx <this-pc-ip> 5201 60      this script sends for 60 s

The device opens one TCP connection per run and sends a header line:

    S1NET TX <seconds>   the device then sends data until its time is up and closes
    S1NET RX <seconds>   this script sends data for <seconds> and closes

Standard library only. Windows: allow Python through the firewall on the first run
(private networks), or the device reports "connect failed".
"""

import argparse
import socket
import sys
import time

CHUNK = 64 * 1024
REPORT_S = 5.0


def local_addresses():
    """Best effort list of this PC's IPv4 addresses, to type into the device console."""
    found = []
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            addr = info[4][0]
            if addr not in found and not addr.startswith("127."):
                found.append(addr)
    except OSError:
        pass
    try:
        # the address the OS would use towards the LAN; no packet is sent
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect(("192.0.2.1", 9))
        addr = probe.getsockname()[0]
        probe.close()
        if addr not in found:
            found.insert(0, addr)
    except OSError:
        pass
    return found


def read_header(conn):
    data = b""
    while b"\n" not in data and len(data) < 64:
        part = conn.recv(64 - len(data))
        if not part:
            break
        data += part
    line, _, rest = data.partition(b"\n")
    words = line.decode("ascii", "replace").split()
    if len(words) != 3 or words[0] != "S1NET" or words[1] not in ("TX", "RX"):
        raise ValueError("unexpected header %r" % line)
    return words[1], int(words[2]), rest


def mbit(nbytes, seconds):
    return nbytes * 8 / 1e6 / seconds if seconds > 0 else 0.0


def serve_one(conn, peer, log):
    conn.settimeout(15)
    mode, seconds, rest = read_header(conn)
    log("%s: device %s for %d s" % (peer, "sends" if mode == "TX" else "receives", seconds))
    total = len(rest) if mode == "TX" else 0
    start = time.monotonic()
    mark_t, mark_b = start, total
    lows = []

    def report(now, final=False):
        nonlocal mark_t, mark_b
        rate = mbit(total - mark_b, now - mark_t)
        if not final:
            lows.append(rate)
        log("  %6.1f s  %7.2f Mbit/s now  %7.2f average" % (now - start, rate, mbit(total, now - start)))
        mark_t, mark_b = now, total

    try:
        if mode == "TX":
            while True:
                data = conn.recv(CHUNK)
                if not data:
                    break
                total += len(data)
                now = time.monotonic()
                if now - mark_t >= REPORT_S:
                    report(now)
        else:
            payload = bytes((i * 31 + 7) & 0xFF for i in range(CHUNK))
            end = start + seconds
            while time.monotonic() < end:
                total += conn.send(payload)
                now = time.monotonic()
                if now - mark_t >= REPORT_S:
                    report(now)
            conn.shutdown(socket.SHUT_WR)
    except socket.timeout:
        log("  TIMEOUT: no data for 15 s (the link stalled or the device restarted)")
    except OSError as exc:
        log("  connection error: %s" % exc)

    elapsed = time.monotonic() - start
    low = min(lows) if lows else mbit(total, elapsed)
    log("RESULT %s: %.1f MB in %.1f s = %.2f Mbit/s average, slowest 5 s interval %.2f Mbit/s"
        % (mode, total / 1048576, elapsed, mbit(total, elapsed), low))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=5201)
    ap.add_argument("--bind", default="0.0.0.0", help="address to listen on (default: all)")
    ap.add_argument("--log", help="also append the output to this file")
    args = ap.parse_args()

    logfile = open(args.log, "a", encoding="utf-8") if args.log else None

    def log(text):
        line = "%s %s" % (time.strftime("%H:%M:%S"), text)
        print(line, flush=True)
        if logfile:
            logfile.write(line + "\n")
            logfile.flush()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(1)
    log("listening on port %d. This PC's addresses: %s" % (args.port, ", ".join(local_addresses()) or "unknown"))
    log("on the device:  net tx <address> %d 60   or   net rx <address> %d 60" % (args.port, args.port))
    try:
        while True:
            conn, addr = srv.accept()
            with conn:
                try:
                    serve_one(conn, "%s:%d" % addr, log)
                except ValueError as exc:
                    log("ignored a connection from %s: %s" % (addr[0], exc))
    except KeyboardInterrupt:
        log("stopped")
    finally:
        srv.close()
        if logfile:
            logfile.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
