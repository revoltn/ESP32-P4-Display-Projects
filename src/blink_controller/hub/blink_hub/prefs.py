"""Each person's notification preferences (kents_plan_v02 1.1: "each signed-in user ... chooses what they get").

Stored per user in the ``user_prefs`` table (additive; created by ``ensure_schema``), edited through
``GET``/``PUT /me/prefs``. ``wants`` is pure: one person's preferences and the facts of one notification
in, yes or no (with the reason) out. ``webpush.py`` asks it for every subscribed person.

Kinds a person can choose:

- ``doorbell``: a press of the doorbell (announced at once, and alerts on doorbell events);
- ``person``, ``vehicle``, ``animal``: an alert whose clip held that kind of thing;
- ``motion``: any movement alert, whatever was seen (also alerts with no label);
- ``health``: the hub's health watch (display offline, drive removed, ...).

Quiet hours are a window in the hub's zone (``system.timezone``); a window whose end is earlier than its
start runs past midnight; equal start and end = the whole day. The doorbell may ring through them.
"""

from __future__ import annotations

import re
import time
from datetime import datetime, tzinfo
from typing import Literal, Sequence

from pydantic import BaseModel, ConfigDict, Field, field_validator

from .config_models import CLOCK_PATTERN, ID_PATTERN
from .db import Database, dumps, loads

Kind = Literal["doorbell", "person", "vehicle", "animal", "motion", "health"]
KINDS: tuple[str, ...] = ("doorbell", "person", "vehicle", "animal", "motion", "health")
LABEL_KINDS = ("person", "vehicle", "animal")

SCHEMA = """
-- One row per signed-in user who changed their notification settings (prefs.py).
CREATE TABLE IF NOT EXISTS user_prefs (
    user       TEXT PRIMARY KEY,
    data_json  TEXT NOT NULL,
    updated_at REAL NOT NULL
);
"""


class _Model(BaseModel):
    model_config = ConfigDict(extra="forbid")


class KindPrefs(_Model):
    doorbell: bool = Field(default=True, description="A press of the doorbell.")
    person: bool = Field(default=True, description="An alert in which a person was seen.")
    vehicle: bool = Field(default=False, description="An alert in which a vehicle was seen.")
    animal: bool = Field(default=False, description="An alert in which an animal was seen.")
    motion: bool = Field(default=False, description="Any movement alert, whatever was seen.")
    health: bool = Field(default=False, description="The hub's health watch: a display offline, the drive removed, ...")


class QuietHours(_Model):
    on: bool = False
    start: str = Field(default="22:00", pattern=CLOCK_PATTERN, description="HH:MM in the hub's time zone.")
    end: str = Field(default="07:00", pattern=CLOCK_PATTERN, description="HH:MM; earlier than start = past midnight; equal = all day.")
    doorbell: bool = Field(default=True, description="A doorbell press still comes through in quiet hours.")


class Prefs(_Model):
    """One person's notification settings. The defaults are what a person gets before changing anything."""

    on: bool = Field(default=True, description="Master switch: no notifications at all when off.")
    kinds: KindPrefs = KindPrefs()
    cameras: Literal["all"] | list[str] = Field(default="all", description="'all', or the camera ids to be told about.")
    quiet: QuietHours = QuietHours()

    @field_validator("cameras")
    @classmethod
    def _camera_ids(cls, v: str | list[str]) -> str | list[str]:
        if isinstance(v, list):
            if len(v) > 64:
                raise ValueError("at most 64 cameras")
            for cam in v:
                if not re.match(ID_PATTERN, cam):
                    raise ValueError(f"not a camera id: {cam!r}")
            return list(dict.fromkeys(v))
        return v


def ensure_schema(db: Database) -> None:
    for statement in SCHEMA.split(";"):
        if statement.strip():
            db.execute(statement)


def load(db: Database, user: str) -> Prefs:
    row = db.one("SELECT data_json FROM user_prefs WHERE user=?", (user,))
    if row is None:
        return Prefs()
    try:
        return Prefs.model_validate(loads(row["data_json"], {}))
    except ValueError:
        return Prefs()  # a row an older hub wrote in another shape: start again from the defaults


def save(db: Database, user: str, prefs: Prefs, now: float | None = None) -> Prefs:
    clean = Prefs.model_validate(prefs.model_dump())
    db.execute(
        "INSERT INTO user_prefs (user, data_json, updated_at) VALUES (?, ?, ?) "
        "ON CONFLICT(user) DO UPDATE SET data_json=excluded.data_json, updated_at=excluded.updated_at",
        (user, dumps(clean.model_dump()), time.time() if now is None else now),
    )
    return clean


# ---- pure: does this person want this notification? ----------------------------------------------


def _minutes(clock: str) -> int:
    return int(clock[:2]) * 60 + int(clock[3:])


def in_quiet(quiet: QuietHours, local: datetime) -> bool:
    if not quiet.on:
        return False
    start, end, now = _minutes(quiet.start), _minutes(quiet.end), local.hour * 60 + local.minute
    if start == end:
        return True
    if start < end:
        return start <= now < end
    return now >= start or now < end


def kind_wanted(kinds: KindPrefs, kind: str, labels: Sequence[str]) -> bool:
    """``kind`` is doorbell, alert, health, test or notice; ``labels`` what an alert's clip held."""
    if kind in ("test", "notice"):
        return True
    if kind == "doorbell":
        return kinds.doorbell
    if kind == "health":
        return kinds.health
    if kind == "alert":
        if kinds.motion:
            return True
        return any(getattr(kinds, label) for label in labels if label in LABEL_KINDS)
    return False


def wants(
    prefs: Prefs, *, kind: str, labels: Sequence[str] = (), camera: str | None = None, ts: float, tz: tzinfo,
) -> tuple[bool, str]:
    """(send?, why not). Kinds: ``doorbell`` (a press, or an alert on a doorbell event), ``alert``, ``health``, and
    ``test`` and ``notice`` (the flood guard's), which always go."""
    if kind in ("test", "notice"):
        return True, ""
    if not prefs.on:
        return False, "off"
    if not kind_wanted(prefs.kinds, kind, labels):
        return False, "kind"
    if camera is not None and prefs.cameras != "all" and camera not in prefs.cameras:
        return False, "camera"
    if in_quiet(prefs.quiet, datetime.fromtimestamp(ts, tz=tz)) and not (kind == "doorbell" and prefs.quiet.doorbell):
        return False, "quiet"
    return True, ""
