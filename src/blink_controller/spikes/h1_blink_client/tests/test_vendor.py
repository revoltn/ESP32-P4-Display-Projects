"""The vendored client is what PROVENANCE.md says it is, and secrets stay out of git."""

from __future__ import annotations

import hashlib
import re
import struct
from pathlib import Path

import pytest

from h1_blink._vendor import blink_live_client
from h1_blink._vendor.blink_live_client import client, immis

SPIKE = Path(__file__).resolve().parent.parent
VENDOR = Path(blink_live_client.__file__).parent
ROW = re.compile(r"^\| `([^`]+)` \| (unchanged|upstream root `LICENSE`)[^|]*\| `([0-9a-f]{64})` \|$")


def provenance_rows() -> dict[str, str]:
    text = (VENDOR / "PROVENANCE.md").read_text(encoding="utf-8")
    return {m.group(1): m.group(3) for line in text.splitlines() if (m := ROW.match(line))}


def test_unchanged_vendored_files_match_the_recorded_hashes():
    rows = provenance_rows()
    assert set(rows) == {
        "__init__.py", "auth.py", "debug.py", "errors.py", "models.py", "immis_ca.pem",
        "NOTICE", "LICENSE",
    }
    for name, digest in rows.items():
        assert hashlib.sha256((VENDOR / name).read_bytes()).hexdigest() == digest, name


def test_the_pinned_commit_is_the_same_everywhere():
    from h1_blink.backends import madmachinations_backend

    text = (VENDOR / "PROVENANCE.md").read_text(encoding="utf-8")
    assert madmachinations_backend.VENDORED_COMMIT in text
    for name in ("client.py", "immis.py"):
        assert madmachinations_backend.VENDORED_COMMIT in (VENDOR / name).read_text(encoding="utf-8")


def test_push_registration_is_not_in_the_vendored_client():
    for name in ("associate_push_token", "acknowledge_push"):
        assert not hasattr(client.BlinkClient, name)
    assert not (VENDOR / "push_registration.py").exists()
    assert not (VENDOR / "push.py").exists()


def test_an_empty_token_gives_upstreams_auth_header_byte_for_byte():
    header = immis.auth_header("G8T1TEST00000001", 4242, "CONNTEST00001")
    upstream = struct.pack(
        ">II16sIBBI64sI16sI", 0x28, 16, b"G8T1TEST00000001", 4242, 1, 8, 64, bytes(64), 16,
        b"CONNTEST00001", 1,
    )
    assert header == upstream and len(header) == 122
    with_token = immis.auth_header("G8T1TEST00000001", 4242, "CONNTEST00001", b"tok")
    assert with_token[34:98] == b"tok" + bytes(61)
    assert with_token[:34] == header[:34] and with_token[98:] == header[98:]


def test_the_relay_ca_bundle_is_certificates_only():
    text = (VENDOR / "immis_ca.pem").read_text(encoding="ascii")
    assert text.count("BEGIN CERTIFICATE") == 10
    assert "PRIVATE KEY" not in text


@pytest.mark.parametrize("pattern", ["state/", "out/", "!h1_blink/_vendor/blink_live_client/immis_ca.pem"])
def test_the_local_gitignore_keeps_tokens_and_results_out_of_git(pattern):
    lines = (SPIKE / ".gitignore").read_text(encoding="utf-8").splitlines()
    assert pattern in lines


def test_default_folders_are_the_ignored_ones(monkeypatch):
    from h1_blink import tokenstore

    monkeypatch.delenv("H1_STATE_DIR", raising=False)
    monkeypatch.delenv("H1_OUT_DIR", raising=False)
    assert tokenstore.default_state_dir() == SPIKE / "state"
    assert tokenstore.default_out_dir() == SPIKE / "out"
