"""SQLite store (WAL) in the private data folder.

One connection, guarded by a lock. Statements are short, so they run on the caller's thread; the
slow work in the hub (hashing, ffprobe, ffmpeg, image scaling) never holds this lock.

``synchronous=FULL`` is deliberate: the ingest path relies on a committed "filing" intent surviving
a power cut (ingest.py), and the write rate is a few clips an hour.
"""

from __future__ import annotations

import json
import sqlite3
import threading
from contextlib import contextmanager
from pathlib import Path
from typing import Any, Iterable, Iterator

SCHEMA_VERSION = 1

_SCHEMA = """
CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

-- One row per display. The key itself is in secrets.json, never here.
CREATE TABLE IF NOT EXISTS devices (
    id             TEXT PRIMARY KEY,
    created_at     REAL NOT NULL,
    registered_at  REAL,
    last_seen_at   REAL,
    online         INTEGER NOT NULL DEFAULT 0,
    ip             TEXT,
    firmware       TEXT,
    hardware       TEXT,
    reset_reason   TEXT,
    caps           TEXT,            -- JSON, as sent at registration
    status         TEXT,            -- JSON, last heartbeat
    status_at      REAL,
    health         TEXT             -- JSON, flags derived from the heartbeat
);

-- Runtime state per camera. Names, order and visibility live in config.json.
CREATE TABLE IF NOT EXISTS cameras (
    id               TEXT PRIMARY KEY,
    created_at       REAL NOT NULL,
    last_motion_at   REAL,          -- start of the newest clip, UTC epoch
    latest_still_id  TEXT,
    latest_still_at  REAL,          -- time the picture was taken, UTC epoch
    latest_source    TEXT           -- 'clip' or 'snapshot'
);

-- The ingest ledger. (volume, src_path, size) is the identity the display asks about.
-- A row outlives its file: after retention deletes the file the row stays (deleted_at set), so
-- the display is never asked to upload a pruned clip again.
CREATE TABLE IF NOT EXISTS clips (
    id             INTEGER PRIMARY KEY AUTOINCREMENT,
    volume         TEXT NOT NULL,
    src_path       TEXT NOT NULL,
    size           INTEGER NOT NULL,
    state          TEXT NOT NULL,   -- partial | filing | complete | rejected
    part_name      TEXT NOT NULL,   -- file name under incoming/
    device_id      TEXT,
    crc32          TEXT,
    sha256         TEXT,
    camera_id      TEXT,
    camera_raw     TEXT,
    layout         TEXT,
    seq            TEXT,
    start_utc      REAL,
    duration_s     REAL,
    codec          TEXT,
    width          INTEGER,
    height         INTEGER,
    has_audio      INTEGER,
    rel_path       TEXT,            -- path under the share, forward slashes
    duplicate_of   INTEGER,         -- clips.id holding the same bytes
    event_id       TEXT,
    reject_count   INTEGER NOT NULL DEFAULT 0,
    reject_reason  TEXT,
    reject_crc     TEXT,
    pipeline       TEXT NOT NULL DEFAULT 'none',   -- none | pending | done | failed
    pipeline_error TEXT,
    created_at     REAL NOT NULL,
    completed_at   REAL,
    deleted_at     REAL,
    UNIQUE (volume, src_path, size)
);
CREATE INDEX IF NOT EXISTS clips_sha ON clips (sha256);
CREATE INDEX IF NOT EXISTS clips_rel ON clips (rel_path);
CREATE INDEX IF NOT EXISTS clips_state ON clips (state);

CREATE TABLE IF NOT EXISTS events (
    id          TEXT PRIMARY KEY,
    ts          REAL NOT NULL,      -- when it happened, UTC epoch
    end_ts      REAL,
    created_at  REAL NOT NULL,
    kind        TEXT NOT NULL,      -- motion | doorbell | system
    source      TEXT NOT NULL,      -- clip | push | system
    camera_id   TEXT,
    clip_id     INTEGER,
    severity    TEXT,               -- detection | alert | NULL for system events
    code        TEXT,               -- system events: device_online, config_rejected, ...
    message     TEXT,
    pinned      INTEGER NOT NULL DEFAULT 0,
    reviewed_by TEXT NOT NULL DEFAULT '[]',
    thumb       INTEGER NOT NULL DEFAULT 0,
    data        TEXT NOT NULL DEFAULT '{}'
);
CREATE INDEX IF NOT EXISTS events_ts ON events (ts DESC, id DESC);
CREATE INDEX IF NOT EXISTS events_camera ON events (camera_id, ts DESC);
CREATE INDEX IF NOT EXISTS events_kind ON events (kind, ts DESC);

CREATE TABLE IF NOT EXISTS stills (
    id         TEXT PRIMARY KEY,
    camera_id  TEXT NOT NULL,
    event_id   TEXT,
    clip_id    INTEGER,
    source     TEXT NOT NULL,       -- clip | snapshot
    role       TEXT NOT NULL,       -- first | best | extra
    t_s        REAL,
    taken_at   REAL NOT NULL,       -- UTC epoch
    score      REAL,
    rel_path   TEXT NOT NULL,
    width      INTEGER,
    height     INTEGER,
    bytes      INTEGER NOT NULL DEFAULT 0,
    created_at REAL NOT NULL
);
CREATE INDEX IF NOT EXISTS stills_event ON stills (event_id);
CREATE INDEX IF NOT EXISTS stills_camera ON stills (camera_id, taken_at DESC);

-- Every journal line a display sends (firmware 0.2.1 and later send all levels; older ones only
-- warnings and errors). The display's own ring holds 64 lines; this is the durable copy.
CREATE TABLE IF NOT EXISTS device_log (
    id         INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id  TEXT NOT NULL,
    ts         REAL NOT NULL,       -- when it happened on the display (hub time if the display did not know)
    received   REAL NOT NULL,
    level      TEXT NOT NULL,       -- info | warn | error
    code       TEXT NOT NULL,       -- wifi, usb, hub, ...
    message    TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS device_log_dev ON device_log (device_id, ts DESC);

-- One row per heartbeat (every 30 s): the figures worth a graph when something goes wrong.
CREATE TABLE IF NOT EXISTS device_metrics (
    device_id  TEXT NOT NULL,
    ts         REAL NOT NULL,
    rssi       INTEGER,
    rssi_min   INTEGER,             -- lowest / highest 10 s sample since the previous heartbeat
    rssi_max   INTEGER,
    drops      INTEGER,             -- Wi-Fi drops since the display booted
    down_s     INTEGER,             -- seconds without Wi-Fi since it booted
    uptime     INTEGER,
    int_free   INTEGER,
    int_min    INTEGER,
    live       INTEGER,
    amp        INTEGER,             -- speaker amplifier powered
    ps         INTEGER,             -- modem power save on
    usb_state  TEXT
);
CREATE INDEX IF NOT EXISTS device_metrics_dev ON device_metrics (device_id, ts);

-- N1 (alerts). Additive only, so SCHEMA_VERSION stays 1 and the previous image still opens this file.
-- What the detector found in an event's clip, one row per kind of thing (person | vehicle | animal).
CREATE TABLE IF NOT EXISTS event_labels (
    event_id TEXT NOT NULL,
    label    TEXT NOT NULL,
    score    REAL NOT NULL,
    frames   INTEGER NOT NULL,
    PRIMARY KEY (event_id, label)
);
CREATE INDEX IF NOT EXISTS event_labels_label ON event_labels (label, event_id);

-- One row per (event, rule) that matched, whether or not anything was sent. Retries rewrite
-- ``deliveries``; the unique key makes a re-run harmless.
CREATE TABLE IF NOT EXISTS alerts (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    event_id      TEXT NOT NULL,
    rule_id       TEXT NOT NULL,          -- 'health:<code>' for system alerts
    camera_id     TEXT,
    ts            REAL NOT NULL,          -- the event's time
    created_at    REAL NOT NULL,
    fired         INTEGER NOT NULL,       -- 0 = matched but held back
    reason        TEXT,                   -- backlog | snoozed | cooldown | cooldown_global | rate_limit
    label         TEXT,
    title         TEXT NOT NULL,
    still_id      TEXT,
    deliveries    TEXT NOT NULL DEFAULT '[]',   -- [{target, state, attempts, error, at}]
    next_retry_at REAL,
    UNIQUE (event_id, rule_id)
);
CREATE INDEX IF NOT EXISTS alerts_cool ON alerts (rule_id, camera_id, ts DESC);

-- Per user: everything at or before read_before counts as read ("mark all reviewed").
CREATE TABLE IF NOT EXISTS user_state (
    user        TEXT PRIMARY KEY,
    read_before REAL NOT NULL DEFAULT 0
);

-- scope: all | camera:<id> | rule:<id>
CREATE TABLE IF NOT EXISTS snoozes (
    scope TEXT PRIMARY KEY,
    until REAL NOT NULL,
    by    TEXT NOT NULL,
    at    REAL NOT NULL
);
"""


class Database:
    def __init__(self, path: Path) -> None:
        self.path = path
        self._lock = threading.RLock()
        self._conn: sqlite3.Connection | None = None

    def open(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        conn = sqlite3.connect(self.path, check_same_thread=False, isolation_level=None)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("PRAGMA synchronous=FULL")
        conn.execute("PRAGMA foreign_keys=ON")
        conn.execute("PRAGMA busy_timeout=5000")
        conn.executescript(_SCHEMA)
        row = conn.execute("SELECT value FROM meta WHERE key='schema_version'").fetchone()
        if row is None:
            conn.execute("INSERT INTO meta (key, value) VALUES ('schema_version', ?)", (str(SCHEMA_VERSION),))
        elif int(row["value"]) > SCHEMA_VERSION:
            conn.close()
            raise RuntimeError(
                f"{self.path} was written by a newer hub (schema {row['value']} > {SCHEMA_VERSION})"
            )
        self._conn = conn

    def close(self) -> None:
        with self._lock:
            if self._conn is not None:
                self._conn.close()
                self._conn = None

    @property
    def conn(self) -> sqlite3.Connection:
        if self._conn is None:
            raise RuntimeError("database is not open")
        return self._conn

    def execute(self, sql: str, params: Iterable[Any] = ()) -> sqlite3.Cursor:
        with self._lock:
            return self.conn.execute(sql, tuple(params))

    def one(self, sql: str, params: Iterable[Any] = ()) -> sqlite3.Row | None:
        with self._lock:
            return self.conn.execute(sql, tuple(params)).fetchone()

    def all(self, sql: str, params: Iterable[Any] = ()) -> list[sqlite3.Row]:
        with self._lock:
            return self.conn.execute(sql, tuple(params)).fetchall()

    def scalar(self, sql: str, params: Iterable[Any] = ()) -> Any:
        row = self.one(sql, params)
        return None if row is None else row[0]

    @contextmanager
    def transaction(self) -> Iterator[sqlite3.Connection]:
        """Several statements, committed together or not at all."""
        with self._lock:
            conn = self.conn
            conn.execute("BEGIN IMMEDIATE")
            try:
                yield conn
            except BaseException:
                conn.execute("ROLLBACK")
                raise
            else:
                conn.execute("COMMIT")

    def get_meta(self, key: str, default: str | None = None) -> str | None:
        value = self.scalar("SELECT value FROM meta WHERE key=?", (key,))
        return default if value is None else value

    def set_meta(self, key: str, value: str) -> None:
        self.execute(
            "INSERT INTO meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value=excluded.value",
            (key, value),
        )


def loads(text: str | None, default: Any = None) -> Any:
    if not text:
        return default
    try:
        return json.loads(text)
    except ValueError:
        return default


def dumps(value: Any) -> str:
    return json.dumps(value, separators=(",", ":"), sort_keys=True)
