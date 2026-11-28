#!/usr/bin/env python3
"""Spike H5: header echo server for testing what Pangolin forwards.

Standard library only. It answers every request with what it saw: the peer
address of the TCP connection and the request headers in arrival order, with
duplicates kept. The page at "/" runs the forged-header tests from the browser,
so the Pangolin session cookie is used without anyone having to copy it.

Values of headers that can carry a session (Cookie, Authorization, anything
with "token" or "session" in its name) are replaced by their length, so the
report can be pasted elsewhere.

Run:  python echo_server.py [--port 8099] [--bind 0.0.0.0]
"""
from __future__ import annotations

import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

IDENTITY_HEADERS = ("remote-user", "remote-email", "remote-name", "remote-role")
FORWARD_HEADERS = ("x-forwarded-for", "x-real-ip", "forwarded", "x-forwarded-host", "x-forwarded-proto")
SECRET_NAMES = ("cookie", "authorization", "proxy-authorization")
SECRET_FRAGMENTS = ("token", "session", "secret", "password")


def is_secret(name: str) -> bool:
    low = name.lower()
    return low in SECRET_NAMES or any(part in low for part in SECRET_FRAGMENTS)


def normalise(name: str) -> str:
    """Header name as a lenient application might match it: case folded, '_' as '-'."""
    return name.lower().replace("_", "-")


def describe(peer: tuple, method: str, path: str, header_items: list[tuple[str, str]]) -> dict:
    headers = []
    for name, value in header_items:
        shown = f"<redacted, {len(value)} chars>" if is_secret(name) else value
        headers.append([name, shown])

    def collect(wanted: tuple[str, ...]) -> dict:
        out: dict[str, list[dict]] = {}
        for name, value in header_items:
            key = normalise(name)
            if key in wanted:
                out.setdefault(key, []).append({"as_sent": name, "value": value})
        return out

    return {
        "peer_ip": peer[0],
        "peer_port": peer[1],
        "method": method,
        "path": path,
        "identity": collect(IDENTITY_HEADERS),
        "forwarding": collect(FORWARD_HEADERS),
        "headers": headers,
    }


PAGE = r"""<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>H5 header test</title>
<style>
 body{font:15px/1.45 system-ui,sans-serif;margin:16px;max-width:980px;color:#111;background:#fafafa}
 table{border-collapse:collapse;width:100%;margin:12px 0}
 td,th{border:1px solid #bbb;padding:6px 8px;text-align:left;vertical-align:top}
 th{background:#eee} code,textarea{font:13px/1.35 ui-monospace,Consolas,monospace}
 textarea{width:100%;height:260px} .ok{color:#0a6b2d;font-weight:600} .bad{color:#b00020;font-weight:600}
 .warn{color:#8a5a00;font-weight:600} button{font:inherit;padding:6px 14px}
</style></head><body>
<h1>Spike H5: what does the proxy forward?</h1>
<p>Open this page <b>through Pangolin</b> after signing in, then press Run. Each test sends a request
to <code>/echo</code> on this same address; the forged ones add identity headers that only the proxy
should be able to set.</p>
<p><button id="run">Run tests</button> <span id="state"></span></p>
<table id="out"><thead><tr><th>Test</th><th>Result</th><th>Identity headers the app received</th></tr></thead><tbody></tbody></table>
<p><b>Address the app saw the request come from:</b> <code id="peer">-</code>
(this is what goes into the hub's <code>trusted_proxies</code>)</p>
<h2>Report</h2>
<p>Copy this into the report file. Session values are already removed.</p>
<textarea id="report" readonly></textarea>
<script>
const marker = 'forged-h5-' + Math.random().toString(36).slice(2, 8);
const tests = [
  {id: 'T1', name: 'Plain request (no forged headers)', headers: {}},
  {id: 'T2', name: 'Forged Remote-User / Email / Name / Role',
   headers: {'Remote-User': marker, 'Remote-Email': marker + '@example.invalid',
             'Remote-Name': marker, 'Remote-Role': 'admin,' + marker}},
  {id: 'T3', name: 'Forged with underscores (Remote_User, Remote_Role)',
   headers: {'Remote_User': marker, 'Remote_Role': 'admin,' + marker}},
  {id: 'T4', name: 'Forged in lower case (remote-user, remote-role)',
   headers: {'remote-user': marker, 'remote-role': 'admin,' + marker}},
  {id: 'T5', name: 'Forged X-Forwarded-For and X-Real-IP (127.0.0.1)',
   headers: {'X-Forwarded-For': '127.0.0.1', 'X-Real-IP': '127.0.0.1'}},
];
function verdict(t, body) {
  const all = [];
  for (const k of Object.keys(body.identity)) for (const e of body.identity[k]) all.push(e);
  const forged = all.filter(e => e.value.includes(marker));
  if (t.id === 'T1') {
    return all.length ? ['ok', 'Identity headers present'] :
      ['warn', 'No identity headers: is this page open through Pangolin, signed in, with header forwarding on?'];
  }
  if (t.id === 'T5') {
    const f = body.forwarding;
    const xff = (f['x-forwarded-for'] || []).map(e => e.value).join(' | ') || '(none)';
    const xri = (f['x-real-ip'] || []).map(e => e.value).join(' | ') || '(none)';
    return ['warn', 'For the record only. X-Forwarded-For: ' + xff + '; X-Real-IP: ' + xri];
  }
  if (!forged.length) return ['ok', 'Forged values did not reach the app'];
  const real = all.filter(e => !e.value.includes(marker));
  return ['bad', real.length ? 'Forged values reached the app NEXT TO the real ones'
                             : 'Forged values reached the app'];
}
function show(body) {
  const rows = [];
  for (const k of Object.keys(body.identity))
    for (const e of body.identity[k]) rows.push(e.as_sent + ': ' + e.value);
  return rows.length ? rows.join('\n') : '(none)';
}
document.getElementById('run').onclick = async () => {
  const tbody = document.querySelector('#out tbody');
  tbody.textContent = '';
  const report = {marker, page_origin: location.origin, when: new Date().toISOString(), results: []};
  for (const t of tests) {
    document.getElementById('state').textContent = 'running ' + t.id + ' ...';
    const tr = tbody.insertRow();
    tr.insertCell().textContent = t.id + ' ' + t.name;
    try {
      const r = await fetch('/echo?test=' + t.id, {headers: t.headers, cache: 'no-store'});
      const body = await r.json();
      const [cls, text] = verdict(t, body);
      const c = tr.insertCell(); c.textContent = text; c.className = cls;
      const pre = document.createElement('pre'); pre.textContent = show(body);
      tr.insertCell().appendChild(pre);
      if (t.id === 'T1') document.getElementById('peer').textContent = body.peer_ip;
      report.results.push({test: t.id, name: t.name, sent: t.headers, verdict: text, echo: body});
    } catch (err) {
      const c = tr.insertCell(); c.textContent = 'request failed: ' + err; c.className = 'bad';
      tr.insertCell();
      report.results.push({test: t.id, name: t.name, sent: t.headers, error: String(err)});
    }
  }
  document.getElementById('state').textContent = 'done';
  document.getElementById('report').value = JSON.stringify(report, null, 2);
};
</script></body></html>
"""


class Handler(BaseHTTPRequestHandler):
    server_version = "h5-echo/1"
    protocol_version = "HTTP/1.1"

    def _send(self, status: int, content_type: str, body: bytes) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _handle(self) -> None:
        length = int(self.headers.get("Content-Length") or 0)
        if length:
            self.rfile.read(length)
        path = self.path.split("?", 1)[0]
        if path == "/":
            self._send(200, "text/html; charset=utf-8", PAGE.encode())
            return
        if path == "/echo":
            info = describe(self.client_address, self.command, self.path, list(self.headers.items()))
            self._send(200, "application/json", json.dumps(info, indent=2).encode())
            return
        self._send(404, "text/plain; charset=utf-8", b"not found\n")

    do_GET = do_HEAD = do_POST = _handle

    def log_message(self, fmt: str, *args) -> None:  # one short line per request, no header values
        print(f"{self.client_address[0]} {self.command} {self.path.split('?', 1)[0]}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", type=int, default=8099)
    parser.add_argument("--bind", default="0.0.0.0")
    args = parser.parse_args()
    server = ThreadingHTTPServer((args.bind, args.port), Handler)
    print(f"h5 echo server on {args.bind}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
