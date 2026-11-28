"""Export to a USB drive (kents_plan_v02 3.3): the plan of an export and its streamed ZIP.

An export is the clips (optionally a still each) of the camera events in a time range, for chosen cameras, laid out
as ``<camera>/<YYYY-MM-DD>/<HH-MM-SS>_<what>.mp4`` in the hub's zone, with a thumbnail beside each clip, plus
``export.csv`` and a self-contained ``index.html`` that plays the clips from the drive without the hub.

The web app writes it in one of two ways: straight into a folder the person picks (the browser's File System Access
API; it fetches each file with the ordinary event routes, using the plan's ``url``), or as one ZIP the hub streams
here: ``zipfile`` writing to a non-seekable sink (data descriptors, ZIP64 when a member needs it), files stored
without compression (clips are compressed already), read and sent 1 MB at a time: no temporary file, constant memory.
"""

from __future__ import annotations

import csv
import html
import io
import re
import zipfile
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any, Iterator

from . import API_PREFIX, tzrule
from .db import loads

# Who may export. THE one place to change it (kents_plan_v02 2.2 and 3.3: family and admin).
EXPORT_ROLES = frozenset({"family", "admin"})
# The web app asks for a confirmation above this size (the cap itself is system.export.max_gb).
CONFIRM_BYTES = 5 * 1024**3
CHUNK = 1 << 20
SAFE = re.compile(r"[^A-Za-z0-9_.-]+")


def can_export(role: str) -> bool:
    return role in EXPORT_ROLES


@dataclass
class Item:
    path: str
    kind: str  # clip | still | thumb | meta
    size: int
    sha256: str | None = None
    event: str | None = None
    camera: str | None = None
    source: Path | None = None
    url: str | None = None
    data: bytes | None = None  # meta files, made in memory


@dataclass
class Entry:
    """One event in the export (a clip, or a doorbell press without one): a row of export.csv and index.html."""

    event: str
    camera: str
    camera_name: str
    ts: float
    length: float | None
    what: str
    labels: str
    alert: str
    clip: str | None = None
    sha256: str | None = None
    thumb: str | None = None
    still: str | None = None


@dataclass
class Plan:
    since: float
    until: float
    zone: str
    cameras: list[str]
    stills: bool
    items: list[Item] = field(default_factory=list)
    entries: list[Entry] = field(default_factory=list)
    missing: int = 0

    @property
    def total_bytes(self) -> int:
        return sum(i.size for i in self.items)

    @property
    def clip_bytes(self) -> int:
        return sum(i.size for i in self.items if i.kind == "clip")

    @property
    def clips(self) -> int:
        return sum(1 for i in self.items if i.kind == "clip")

    @property
    def presses(self) -> int:
        return sum(1 for e in self.entries if e.clip is None)

    def meta(self) -> dict[str, str]:
        return {i.path: (i.data or b"").decode("utf-8") for i in self.items if i.kind == "meta"}


def _what(kind: str, labels: list[tuple[str, float]]) -> str:
    if kind == "doorbell":
        return "doorbell"
    return labels[0][0] if labels else "movement"


def build(hub, *, since: float, until: float, cameras: list[str] | None, stills: bool) -> Plan:
    """The files of an export, in camera order then time. Reads only the database and the files' sizes."""
    doc = hub.config.doc
    zone = doc.system.timezone
    tz = tzrule.get_zone(zone)
    known = [c for c in doc.system.cameras]
    names = {c.id: c.name for c in known}
    order = {c.id: i for i, c in enumerate(sorted(known, key=lambda c: c.order))}
    wanted = list(dict.fromkeys(cameras)) if cameras else [c.id for c in sorted(known, key=lambda c: c.order) if c.visible]
    plan = Plan(since=since, until=until, zone=zone, cameras=wanted, stills=stills)
    if not wanted:
        return plan
    share = hub.settings.share_dir
    rows = hub.db.all(
        "SELECT e.id, e.camera_id, e.ts, e.end_ts, e.kind, e.thumb, c.rel_path, c.size, c.sha256, c.duration_s, "
        "  (c.id IS NOT NULL AND c.rel_path IS NOT NULL AND c.deleted_at IS NULL) AS has_clip, "
        "  (SELECT a.title FROM alerts a WHERE a.event_id = e.id AND a.fired = 1 ORDER BY a.id LIMIT 1) AS alert_title, "
        "  (SELECT json_group_array(json_array(l.label, l.score)) FROM event_labels l WHERE l.event_id = e.id) AS labels "
        "FROM events e LEFT JOIN clips c ON c.id = e.clip_id "
        f"WHERE e.kind IN ('motion', 'doorbell') AND e.ts >= ? AND e.ts < ? AND e.camera_id IN ({','.join('?' * len(wanted))}) "
        "ORDER BY e.ts, e.id",
        [since, until, *wanted],
    )
    rows = sorted(rows, key=lambda r: (order.get(r["camera_id"], len(order)), r["ts"], r["id"]))
    used: set[str] = set()
    tree = share / "thumbs"
    for r in rows:
        labels = sorted(((str(a), float(b)) for a, b in loads(r["labels"], [])), key=lambda x: -x[1])
        what = _what(r["kind"], labels)
        when = datetime.fromtimestamp(r["ts"], tz=tz)
        camera = r["camera_id"]
        stem = f"{SAFE.sub('_', camera)}/{when:%Y-%m-%d}/{when:%H-%M-%S}_{what}"
        if stem in used:
            n = 2
            while f"{stem}_{n}" in used:
                n += 1
            stem = f"{stem}_{n}"
        used.add(stem)
        length = (r["end_ts"] - r["ts"]) if r["end_ts"] is not None else r["duration_s"]
        entry = Entry(
            event=r["id"], camera=camera, camera_name=names.get(camera, camera), ts=float(r["ts"]),
            length=float(length) if length else None, what=what,
            labels=", ".join(f"{k} {round(s * 100)}%" for k, s in labels), alert=r["alert_title"] or "",
        )
        if r["has_clip"]:
            source = share / r["rel_path"]
            try:
                size = source.stat().st_size
            except OSError:
                plan.missing += 1
                continue
            entry.clip, entry.sha256 = f"{stem}.mp4", r["sha256"]
            plan.items.append(Item(f"{stem}.mp4", "clip", size, r["sha256"], r["id"], camera, source, f"{API_PREFIX}/events/{r['id']}/clip"))
            thumb = tree / f"{r['id']}.webp"
            if r["thumb"] and thumb.is_file():
                entry.thumb = f"{stem}.webp"
                plan.items.append(Item(entry.thumb, "thumb", thumb.stat().st_size, None, r["id"], camera, thumb, f"{API_PREFIX}/events/{r['id']}/thumb"))
            if stills:
                still = hub.db.one(
                    "SELECT id, rel_path FROM stills WHERE event_id=? ORDER BY role='best' DESC, t_s, id LIMIT 1", (r["id"],)
                )
                if still is not None and (share / still["rel_path"]).is_file():
                    path = share / still["rel_path"]
                    entry.still = f"{stem}.jpg"
                    plan.items.append(Item(entry.still, "still", path.stat().st_size, None, r["id"], camera, path, f"{API_PREFIX}/stills/{still['id']}"))
        elif r["kind"] != "doorbell":
            continue  # a clip event whose clip is gone (retention): nothing to export
        plan.entries.append(entry)
    for name, data in (("export.csv", render_csv(plan, tz)), ("index.html", render_index(plan, tz))):
        plan.items.append(Item(name, "meta", len(data), data=data))
    return plan


def render_csv(plan: Plan, tz) -> bytes:
    out = io.StringIO()
    w = csv.writer(out, lineterminator="\r\n")
    w.writerow(["camera", "camera_name", "start", "length_s", "what", "labels", "alert", "file", "sha256", "event"])
    for e in plan.entries:
        w.writerow([
            e.camera, e.camera_name, datetime.fromtimestamp(e.ts, tz=tz).isoformat(timespec="seconds"),
            f"{e.length:.1f}" if e.length else "", e.what, e.labels, e.alert, e.clip or "", e.sha256 or "", e.event,
        ])
    return out.getvalue().encode("utf-8-sig")  # the mark lets spreadsheet programs read UTF-8


_PAGE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Blink export {title}</title>
<style>
:root {{ color-scheme: light dark; --bg: #f6f7f9; --fg: #1c2026; --muted: #5c6470; --card: #fff; --line: #d9dde3; --ok: #1a7f37; --door: #0284c7; }}
@media (prefers-color-scheme: dark) {{ :root {{ --bg: #0f1216; --fg: #e6e9ee; --muted: #9aa3ae; --card: #171b21; --line: #2c333d; --ok: #4ac26b; --door: #38bdf8; }} }}
body {{ margin: 0; background: var(--bg); color: var(--fg); font: 15px/1.45 system-ui, sans-serif; }}
main {{ max-width: 1100px; margin: 0 auto; padding: 16px; }}
h1 {{ font-size: 1.4rem; margin: 0 0 4px; }} h2 {{ margin: 24px 0 8px; font-size: 1.15rem; }}
.muted {{ color: var(--muted); }} nav a {{ margin-right: 12px; }}
ul {{ list-style: none; padding: 0; margin: 0; display: grid; grid-template-columns: repeat(auto-fill, minmax(min(100%, 320px), 1fr)); gap: 12px; }}
li {{ background: var(--card); border: 1px solid var(--line); border-radius: 10px; padding: 8px; }}
li.alert {{ border-left: 5px solid var(--ok); }} li.doorbell {{ border-left: 5px solid var(--door); }}
video, img {{ width: 100%; aspect-ratio: 16 / 9; background: #000; border-radius: 6px; display: block; }}
.when {{ font-weight: 600; }}
</style>
</head>
<body>
<main>
<h1>Blink export</h1>
<p class="muted">{range} ({zone}) &middot; {clips} clips &middot; made {made}. Files are in one folder per camera and day; export.csv lists them with their SHA-256.</p>
<nav>{nav}</nav>
{sections}
</main>
</body>
</html>
"""


def render_index(plan: Plan, tz) -> bytes:
    esc = html.escape
    sections = []
    nav = []
    for cam in plan.cameras:
        entries = [e for e in plan.entries if e.camera == cam]
        if not entries:
            continue
        name = entries[0].camera_name
        anchor = SAFE.sub("_", cam)
        nav.append(f'<a href="#{esc(anchor)}">{esc(name)} ({len(entries)})</a>')
        items = []
        for e in entries:
            when = datetime.fromtimestamp(e.ts, tz=tz)
            facts = [esc(e.what.capitalize() if e.what != "doorbell" else "Doorbell press")]
            if e.labels:
                facts.append(esc(e.labels))
            if e.length:
                facts.append(f"{e.length:.0f} s")
            if e.alert:
                facts.append(f"alert: {esc(e.alert)}")
            if e.clip:
                poster = f' poster="{esc(e.thumb)}"' if e.thumb else ""
                media = f'<video controls preload="none"{poster} src="{esc(e.clip)}"></video>'
            elif e.still:
                media = f'<img src="{esc(e.still)}" alt="">'
            else:
                media = ""
            css = "doorbell" if e.what == "doorbell" else "alert" if e.alert else ""
            items.append(
                f'<li class="{css}">{media}<div class="when">{when:%a %d %b %Y %H:%M:%S}</div><div class="muted">{" &middot; ".join(facts)}</div>'
                + (f'<div><a href="{esc(e.clip)}">{esc(e.clip)}</a></div>' if e.clip else "") + "</li>"
            )
        sections.append(f'<h2 id="{esc(anchor)}">{esc(name)}</h2>\n<ul>\n' + "\n".join(items) + "\n</ul>")
    start = datetime.fromtimestamp(plan.since, tz=tz)
    end = datetime.fromtimestamp(plan.until, tz=tz)
    page = _PAGE.format(
        title=f"{start:%Y-%m-%d %H:%M}", range=f"{start:%a %d %b %Y %H:%M} to {end:%a %d %b %Y %H:%M}", zone=esc(plan.zone),
        clips=sum(1 for e in plan.entries if e.clip), made=datetime.now(tz=tz).strftime("%Y-%m-%d %H:%M"),
        nav=" ".join(nav) or '<span class="muted">Nothing in this range.</span>', sections="\n".join(sections),
    )
    return page.encode("utf-8")


class _Sink(io.RawIOBase):
    """Where zipfile writes: a buffer the response drains. Not seekable, so zipfile writes data descriptors."""

    def __init__(self) -> None:
        self._buf = bytearray()
        self._pos = 0

    def writable(self) -> bool:
        return True

    def write(self, b: Any) -> int:
        self._buf += b
        self._pos += len(b)
        return len(b)

    def tell(self) -> int:
        return self._pos

    def take(self) -> bytes:
        out = bytes(self._buf)
        self._buf.clear()
        return out


def stream_zip(plan: Plan) -> Iterator[bytes]:
    """The export as a ZIP, chunk by chunk. Members are stored; ZIP64 is used where a member or the archive needs it."""
    tz = tzrule.get_zone(plan.zone)
    sink = _Sink()
    with zipfile.ZipFile(sink, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as zf:
        for item in plan.items:
            stamp = datetime.now(tz=tz)
            if item.event and item.source is not None:
                stamp = datetime.fromtimestamp(item.source.stat().st_mtime, tz=tz)
            info = zipfile.ZipInfo(item.path, date_time=stamp.timetuple()[:6] if stamp.year >= 1980 else (1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_STORED
            info.file_size = item.size
            info.external_attr = 0o644 << 16
            with zf.open(info, "w") as dst:
                if item.data is not None:
                    dst.write(item.data)
                else:
                    with open(item.source, "rb") as src:  # type: ignore[arg-type]
                        while chunk := src.read(CHUNK):
                            dst.write(chunk)
                            yield sink.take()
            yield sink.take()
    yield sink.take()


def zip_name(plan: Plan) -> str:
    tz = tzrule.get_zone(plan.zone)
    a = datetime.fromtimestamp(plan.since, tz=tz)
    b = datetime.fromtimestamp(plan.until, tz=tz)
    return f"blink-export_{a:%Y-%m-%d_%H%M}_to_{b:%Y-%m-%d_%H%M}.zip"
