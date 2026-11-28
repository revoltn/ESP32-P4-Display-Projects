#!/usr/bin/env python3
"""Fill a TEST hub's database with many made-up camera events, for the web app's timeline tests.

    uv run python tools/seed_timeline.py --data <data dir> --share <share dir> [--days 9] [--per-day 200]

Only for a throw-away hub (the end-to-end tests' own folders under webapp/_e2e/): it writes straight into
``hub.sqlite`` and ``thumbs/``. Every made-up event borrows the clip, stills and thumbnail of a real event already
filed (the fake card's clips), so pictures show and clips play; nothing new is recorded or uploaded. The mix is
roughly a real week: busy mornings and afternoons, quiet nights, bursts, about 7 % alerts (green), a third with a
person, vehicle or animal (yellow), the rest nothing found (grey), and two to four doorbell presses a day.
Deterministic for a given ``--seed`` and ``--now``. Prints a JSON summary.
"""

from __future__ import annotations

import argparse
import json
import math
import random
import shutil
import sqlite3
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from blink_hub import ids  # noqa: E402

LABEL_TITLES = {"person": "Person at {camera}", "vehicle": "Vehicle at {camera}", "animal": "Animal at {camera}"}


def activity(hour: float) -> float:
    """Relative movement by hour of day: two busy humps, a quiet night."""
    morning = math.exp(-((hour - 8.0) ** 2) / 3.0)
    afternoon = math.exp(-((hour - 17.0) ** 2) / 6.0)
    return 0.08 + morning + 1.2 * afternoon


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--data", type=Path, required=True, help="the hub's data folder (holds hub.sqlite)")
    parser.add_argument("--share", type=Path, required=True, help="the hub's share folder (holds config/ and thumbs/)")
    parser.add_argument("--days", type=int, default=9)
    parser.add_argument("--per-day", type=int, default=200, help="events per day over all cameras, on average")
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--now", type=float, default=None, help="epoch seconds; default: the clock")
    args = parser.parse_args()

    now = args.now if args.now is not None else time.time()
    rng = random.Random(args.seed)
    config = json.loads((args.share / "config" / "config.json").read_text(encoding="utf-8"))
    cameras = [c for c in config["system"]["cameras"] if c.get("visible", True)]
    names = {c["id"]: c["name"] for c in cameras}
    doorbells = [c["id"] for c in cameras if c.get("type") == "doorbell"] or [c["id"] for c in cameras if "door" in c["id"]][:1]

    db = sqlite3.connect(args.data / "hub.sqlite", timeout=30, isolation_level=None)
    db.row_factory = sqlite3.Row
    db.execute("PRAGMA busy_timeout=30000")
    sources = db.execute(
        "SELECT e.id, e.camera_id, e.clip_id FROM events e JOIN clips c ON c.id = e.clip_id "
        "WHERE e.kind='motion' AND e.thumb=1 AND c.rel_path IS NOT NULL AND c.deleted_at IS NULL ORDER BY e.ts"
    ).fetchall()
    if not sources:
        sys.exit("no filed clips with a thumbnail to borrow: upload the fake card first")
    stills = {s["id"]: db.execute("SELECT * FROM stills WHERE event_id=? ORDER BY t_s, id", (s["id"],)).fetchall() for s in sources}
    by_camera: dict[str, list[sqlite3.Row]] = {}
    for s in sources:
        by_camera.setdefault(s["camera_id"], []).append(s)
    thumbs = args.share / "thumbs"

    # When things happen: per day, per camera, a burst-y Poisson-ish draw shaped by the hour.
    plan: list[tuple[float, str, str]] = []  # (ts, camera, kind)
    start_day = now - args.days * 86400
    weight = sum(activity(h + 0.5) for h in range(24))
    for day in range(args.days):
        for cam in cameras:
            share = args.per_day / len(cameras)
            for hour in range(24):
                mean = share * activity(hour + 0.5) / weight
                n = sum(1 for _ in range(int(mean * 4) + 4) if rng.random() < mean / (int(mean * 4) + 4))
                for _ in range(n):
                    t = start_day + day * 86400 + hour * 3600 + rng.random() * 3600
                    plan.append((t, cam["id"], "motion"))
                    # Movement comes in bursts: a few more clips just after.
                    for k in range(rng.choice((0, 0, 0, 1, 2, 4))):
                        plan.append((t + 40 * (k + 1) + rng.random() * 20, cam["id"], "motion"))
        for _ in range(rng.randint(2, 4)):
            if doorbells:
                plan.append((start_day + day * 86400 + rng.uniform(7, 20) * 3600, doorbells[0], "doorbell"))
    # A busy stretch five hours ago on the first camera: thirty clips in twenty minutes (a cluster when zoomed out).
    for k in range(30):
        plan.append((now - 5 * 3600 + k * 40, cameras[0]["id"], "motion"))
    # A doorbell press 2.5 hours ago with nothing else on that camera for 20 minutes either side (a lone marker).
    if doorbells:
        press = now - 2.5 * 3600
        plan = [p for p in plan if not (p[1] == doorbells[0] and abs(p[0] - press) < 1200)]
        plan.append((press, doorbells[0], "doorbell"))
    plan = sorted(p for p in plan if p[0] < now - 30)

    counts = {"green": 0, "yellow": 0, "grey": 0, "doorbell": 0}
    created = time.time()
    db.execute("BEGIN IMMEDIATE")
    try:
        for ts, cam, kind in plan:
            event_id = ids.event_id()
            if kind == "doorbell":
                db.execute(
                    "INSERT INTO events (id, ts, created_at, kind, source, camera_id, severity, data) VALUES (?, ?, ?, 'doorbell', 'push', ?, 'detection', '{}')",
                    (event_id, ts, created, cam),
                )
                counts["doorbell"] += 1
                counts["green"] += 1
                continue
            src = rng.choice(by_camera.get(cam) or sources)
            length = rng.choice((6, 8, 10, 12, 15, 20, 30, 45))
            roll = rng.random()
            labels: dict[str, float] = {}
            if roll < 0.40:
                kind_seen = rng.choices(("person", "vehicle", "animal"), weights=(6, 3, 1))[0]
                labels[kind_seen] = round(rng.uniform(0.45, 0.97), 3)
                if rng.random() < 0.15:
                    other = rng.choice([k for k in ("person", "vehicle", "animal") if k != kind_seen])
                    labels[other] = round(rng.uniform(0.35, 0.7), 3)
            alerted = bool(labels) and roll < 0.07
            if labels:
                top = max(labels, key=labels.get)
                analysis = {
                    "v": 1, "state": "done", "detector": "seed", "planned": 8, "partial": False, "ms": 900, "labels": labels,
                    "hits": [{"f": 3, "k": top, "l": top, "s": labels[top], "b": [0.32, 0.28, 0.22, 0.5]}],
                    "best": {"f": 3, "t": 1.5, "k": top, "s": labels[top], "b": [0.32, 0.28, 0.22, 0.5]},
                }
            else:
                analysis = {"skipped": "no_model"} if rng.random() < 0.2 else {"v": 1, "state": "done", "labels": {}, "hits": [], "best": None}
            db.execute(
                "INSERT INTO events (id, ts, end_ts, created_at, kind, source, camera_id, clip_id, severity, thumb, data) "
                "VALUES (?, ?, ?, ?, 'motion', 'clip', ?, ?, ?, 1, ?)",
                (event_id, ts, ts + length, created, cam, src["clip_id"], "alert" if alerted else "detection",
                 json.dumps({"analysis": analysis}, separators=(",", ":"))),
            )
            for label, score in labels.items():
                db.execute("INSERT INTO event_labels (event_id, label, score, frames) VALUES (?, ?, ?, ?)", (event_id, label, score, rng.randint(1, 6)))
            if labels:
                top = max(labels, key=labels.get)
                title = LABEL_TITLES[top].format(camera=names.get(cam, cam))
                # Every labelled clip matched a rule; most were held back (cooldown), a few fired.
                db.execute(
                    "INSERT INTO alerts (event_id, rule_id, camera_id, ts, created_at, fired, reason, label, title, deliveries) "
                    "VALUES (?, 'seeded', ?, ?, ?, ?, ?, ?, ?, '[]')",
                    (event_id, cam, ts, ts + 20, 1 if alerted else 0, None if alerted else "cooldown", top, title),
                )
            for i, s in enumerate(stills[src["id"]]):
                role = "best" if labels and i == len(stills[src["id"]]) - 1 else ("first" if i == 0 else "extra")
                db.execute(
                    "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, score, rel_path, width, height, bytes, created_at) "
                    "VALUES (?, ?, ?, ?, 'clip', ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (ids.still_id(), cam, event_id, src["clip_id"], role, s["t_s"], ts + (s["t_s"] or 0), s["score"], s["rel_path"],
                     s["width"], s["height"], s["bytes"], created),
                )
            source_thumb = thumbs / f"{src['id']}.webp"
            if source_thumb.is_file():
                shutil.copyfile(source_thumb, thumbs / f"{event_id}.webp")
            counts["green" if alerted else "yellow" if labels else "grey"] += 1
        db.execute("COMMIT")
    except BaseException:
        db.execute("ROLLBACK")
        raise
    finally:
        db.close()
    print(json.dumps({"ok": True, "events": len(plan), "days": args.days, "counts": counts, "cameras": list(names)}))


if __name__ == "__main__":
    main()
