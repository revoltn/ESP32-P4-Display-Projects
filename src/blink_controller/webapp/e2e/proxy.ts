// A stand-in for Pangolin: a reverse proxy on 127.0.0.1 that forwards everything (HTTP and the
// WebSocket upgrade) to the hub's web listener and sets the identity headers on every request,
// downloads included, after dropping any Remote-* header the browser sent. One port per role.
// Like Pangolin's Traefik it keeps the browser's Host header, which the hub's Origin rule (websec.py)
// compares with the Origin of every change: the browser's own address is the app's address.

import http from 'node:http';
import net from 'node:net';

function forwardedHeaders(incoming: http.IncomingHttpHeaders, identity: Record<string, string>, targetPort: number): Record<string, string | string[]> {
  const out: Record<string, string | string[]> = {};
  for (const [name, value] of Object.entries(incoming)) {
    if (value === undefined || name.toLowerCase().startsWith('remote-')) continue;
    out[name] = value;
  }
  for (const [name, value] of Object.entries(identity)) out[name] = value;
  out.host = incoming.host ?? `127.0.0.1:${targetPort}`;
  return out;
}

export function startProxy(listenPort: number, targetPort: number, identity: Record<string, string>): Promise<http.Server> {
  const server = http.createServer((req, res) => {
    const upstream = http.request(
      { host: '127.0.0.1', port: targetPort, method: req.method, path: req.url, headers: forwardedHeaders(req.headers, identity, targetPort) },
      (up) => {
        res.writeHead(up.statusCode ?? 502, up.headers);
        up.pipe(res);
      },
    );
    upstream.on('error', () => {
      if (!res.headersSent) res.writeHead(502);
      res.end();
    });
    req.pipe(upstream);
  });

  server.on('upgrade', (req: http.IncomingMessage, socket: net.Socket, head: Buffer) => {
    const up = net.connect(targetPort, '127.0.0.1', () => {
      const headers = forwardedHeaders(req.headers, identity, targetPort);
      let raw = `${req.method} ${req.url} HTTP/1.1\r\n`;
      for (const [name, value] of Object.entries(headers)) {
        for (const v of Array.isArray(value) ? value : [value]) raw += `${name}: ${v}\r\n`;
      }
      up.write(`${raw}\r\n`);
      if (head.length) up.write(head);
      socket.pipe(up).pipe(socket);
    });
    up.on('error', () => socket.destroy());
    socket.on('error', () => up.destroy());
  });

  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(listenPort, '127.0.0.1', () => resolve(server));
  });
}
