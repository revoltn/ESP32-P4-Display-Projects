"""Tests for the H5 echo server. Run:  python -m unittest test_echo -v"""
from __future__ import annotations

import http.client
import json
import threading
import unittest
from http.server import ThreadingHTTPServer

import echo_server
import probe_direct


class EchoServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), echo_server.Handler)
        cls.port = cls.server.server_address[1]
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.server.shutdown()
        cls.server.server_close()

    def raw_get(self, path: str, header_lines: list[tuple[str, str]]) -> tuple[int, bytes]:
        """Send headers exactly as given, duplicates and odd spellings included."""
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        conn.putrequest("GET", path)
        for name, value in header_lines:
            conn.putheader(name, value)
        conn.endheaders()
        response = conn.getresponse()
        body = response.read()
        conn.close()
        return response.status, body

    def test_page_is_served(self) -> None:
        status, body = self.raw_get("/", [])
        self.assertEqual(status, 200)
        self.assertIn(b"Spike H5", body)

    def test_unknown_path_is_404(self) -> None:
        status, _ = self.raw_get("/nope", [])
        self.assertEqual(status, 404)

    def test_echo_reports_peer_and_identity(self) -> None:
        status, body = self.raw_get("/echo", [("Remote-User", "kim"), ("Remote-Role", "admin")])
        self.assertEqual(status, 200)
        echo = json.loads(body)
        self.assertEqual(echo["peer_ip"], "127.0.0.1")
        self.assertEqual(echo["identity"]["remote-user"], [{"as_sent": "Remote-User", "value": "kim"}])
        self.assertEqual(echo["identity"]["remote-role"][0]["value"], "admin")

    def test_duplicate_identity_headers_are_all_kept_in_order(self) -> None:
        _, body = self.raw_get("/echo", [("Remote-User", "real"), ("Remote-User", "forged")])
        values = [e["value"] for e in json.loads(body)["identity"]["remote-user"]]
        self.assertEqual(values, ["real", "forged"])

    def test_underscore_and_case_variants_are_grouped_but_shown_as_sent(self) -> None:
        _, body = self.raw_get("/echo", [("Remote_User", "a"), ("remote-user", "b")])
        entries = json.loads(body)["identity"]["remote-user"]
        self.assertEqual([e["as_sent"] for e in entries], ["Remote_User", "remote-user"])

    def test_session_values_are_redacted(self) -> None:
        secret = "p_session=abcdef0123456789"
        _, body = self.raw_get(
            "/echo",
            [("Cookie", secret), ("Authorization", "Bearer zzz"), ("X-Access-Token", "tok"), ("Accept", "*/*")],
        )
        self.assertNotIn(b"abcdef0123456789", body)
        self.assertNotIn(b"Bearer zzz", body)
        headers = dict((n.lower(), v) for n, v in json.loads(body)["headers"])
        self.assertEqual(headers["cookie"], f"<redacted, {len(secret)} chars>")
        self.assertTrue(headers["x-access-token"].startswith("<redacted"))
        self.assertEqual(headers["accept"], "*/*")

    def test_forwarding_headers_are_reported(self) -> None:
        _, body = self.raw_get("/echo", [("X-Forwarded-For", "10.0.0.9, 172.18.0.1"), ("X-Real-IP", "10.0.0.9")])
        forwarding = json.loads(body)["forwarding"]
        self.assertEqual(forwarding["x-forwarded-for"][0]["value"], "10.0.0.9, 172.18.0.1")
        self.assertEqual(forwarding["x-real-ip"][0]["value"], "10.0.0.9")

    def test_direct_probe_sees_its_own_forged_headers(self) -> None:
        echo = probe_direct.probe(f"http://127.0.0.1:{self.port}")
        self.assertEqual(echo["identity"]["remote-role"][0]["value"], "admin")
        text = probe_direct.summarise(echo)
        self.assertIn("127.0.0.1", text)
        self.assertIn("headers alone prove nothing", text)


if __name__ == "__main__":
    unittest.main()
