# Provenance: `blink_live_client` (vendored)

> **Hub copy.** Since 2026-11-21 these files are also carried by the hub at
> `hub/blink_hub/_vendor/blink_live_client/`, used by `hub/blink_hub/blink_cloud.py`; the hub's
> request guard is `hub/blink_hub/blink_guard.py`. The hub's `client.py` has two more changes, marked
> in its header and found on the first real sign-in: Blink's home screen sent a `Client-Id` header
> that is not a plain number, and upstream's `remote_id()` check on it failed the whole read (the
> header only served push registration, so it is now ignored); and `discover()` skips and logs a row
> whose id is not a plain number instead of failing. Since 2026-11-22 the hub's `immis.py` also reads
> message type 0x0C (the camera's audio config, a fixed 9 bytes with no payload, as in blinkpy PR
> #1303) without treating its last four bytes as a length, and counts the other message types it
> skips; this is for experimental talk (`hub/blink_hub/talk.py`). Since 2026-11-28 it also keeps the
newest 64 non-media messages with their arrival time (`control`, `control_total`) so a talk try can
log what the relay said during it (`docs/talk_uplink_research_v01.md`). The SHA256 table below is the
> spike's copy. The text below was written for spike H1.

| | |
|---|---|
| Upstream | <https://github.com/madmachinations/blink> ("Blink Live" Home Assistant integration) |
| Commit | `ef2a7fd3963e69c965ffb5c419e6a08cb7d83179` (branch `main`) |
| Taken from | `custom_components/blink_live/blink_live_client/` |
| Archive | `blink-ef2a7fd.zip`, SHA256 `0a591465accee0fc5c3fe3b6804a8713ef833a08af1c7676d3c4fbc786d5bbb1` (see `reference/madmachinations-blink/README.md`) |
| Copied | 2026-11-21, for spike H1 of `src/blink_controller` |
| Licence | MIT, "Copyright (c) 2026 Blink Live contributors": `LICENSE` here is the repository's root `LICENSE`, byte for byte. `NOTICE` is upstream's own, kept because the relay layout and CA bundle are credited there. |

## Why it is vendored and not installed

Upstream's packaging (`pyproject.toml`, distribution `blink-live-cli`) requires Python 3.13 or later; the
hub is pinned to Python 3.12 (technical approach 5.1). The client itself needs only `aiohttp` and the
standard library and runs unchanged on 3.12. Vendoring also lets the spike leave out the parts it must
not run (push registration) instead of trusting a flag.

## Files

| File | State | SHA256 of the file here |
|---|---|---|
| `__init__.py` | unchanged | `52a1e219de7a37e45fcaab3299fb23c3efab8316a79a141e327477d5ffb83420` |
| `auth.py` | unchanged | `2779b525f9c9f88c302f56b73145cff4fff3e6fc64b4b52413f0c0c477118abc` |
| `debug.py` | unchanged | `8f15da3d9a3394dd2fd88ff60bc2daa77276ef71e53b4079eabbeabfa3a493eb` |
| `errors.py` | unchanged | `4fee856a0389dbd32514da089b9734c9d44e839f0154f7cca5121489a7e4cc55` |
| `models.py` | unchanged | `21be0a96e201a61bf0f81314ddf4f5a34d4607e2f3ce82fb70c96098dc5b1404` |
| `immis_ca.pem` | unchanged (10 public CA certificates, no keys) | `fc9ed7beb485d4c655012c89ce44cddedace1fd64ab0f27bc323223d3e9f9dbb` |
| `NOTICE` | unchanged | `3fa40e9b335827a0be0e6450fcce0d07d2bb944feec1d2bd74b053d32dbcdd55` |
| `LICENSE` | upstream root `LICENSE` | `e420ba2f20537345495df701e550c7780c9a547f8f8681b884d1b4320a596b19` |
| `client.py` | **modified** (also for spike H4, see "Spike H4" below) (upstream `68ea990e…`) | `f30522f923eff1459b169ad055ba14f84f724341a09cd900a40270e21ee636bb` |
| `immis.py` | **modified**, see below (upstream `d67bf327…`) | `a343b2fc2929d4b9ef679c884ff3b1ce2585c5b0035caf99531103cde2adc762` |

`tests/test_vendor.py` checks the unchanged files against this table, so an accidental edit shows up.

Not vendored: `cli.py`, `gateway.py`, `notification_log.py`, `push.py`, `push_proto.py`,
`push_registration.py`, `recordings.py`, `rtsp.py`, `storage.py`, `py.typed`. None of the vendored files
imports them.

## Local modifications

Each modified file says so in a comment at its top, and each changed line is marked "spike H1".

1. `client.py`: `associate_push_token()` and `acknowledge_push()` are removed. They register the client
   for Blink's push notifications (`POST /clients/{id}/update`) and acknowledge pushes
   (`POST /api/v2/notification`). That is spike H4, which needs the owner's consent first (technical
   approach 5.8). The spike's request guard (`h1_blink/reqlog.py`) refuses both paths as well.
2. `immis.py`: `auth_header()` and `ImmisStream()` take an optional live-view token for the 64-byte
   token field of the relay's auth header. Upstream always sends 64 zero bytes there. With an empty
   token (the default) the header is byte-for-byte upstream's. Rule B27 (real token first) needs the
   real one, and `h1 live --token empty` still sends upstream's zeros.

Nothing else is changed. In particular the relay client still refuses any media payload that does not
start with an MPEG-TS sync byte (`Unsupported IMMIS video framing`), because H1 is meant to show how
the library behaves as shipped; blinkpy gets the resync patch only because the design names it.

## Spike H4 (2026-11-28, this copy only)

`client.py` again: the home screen's `Client-Id` header is also kept in a conservative form
(`header_client_id`, `[A-Za-z0-9_-]{1,64}`) and its shape is logged at most once an hour (`id_shape()`, never the
value); `associate_push_token()` and `acknowledge_push()` are back, taking the client id as an argument (the hub
chooses it) instead of reading the numeric header, with the body's `client_name` set to "Blink Hub". The hub's
request guard (`blink_guard.py`) refuses both calls unless both push switches are on. The push receiver itself
is not vendored here: it lives in `hub/blink_push/` (adapted from upstream `push.py`, `push_proto.py` and
`push_registration.py`, with its own `NOTICE`).

## Updating

Download the new commit, diff `client.py`, `auth.py` and `immis.py` against these copies, re-apply the
two changes, update the table and `VENDORED_COMMIT` in `h1_blink/backends/madmachinations_backend.py`,
and run `uv run pytest`.
