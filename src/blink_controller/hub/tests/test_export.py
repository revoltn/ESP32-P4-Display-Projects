"""Export to a USB drive (kents_plan_v02 3.3): GET /export/plan, GET /export.zip, POST /export/log."""

from __future__ import annotations

import csv
import hashlib
import io
import time
import zipfile

import pytest
import yaml

import export_contract
from blink_hub import export as exporter
from blink_hub.db import dumps

from conftest import Running

# 2026-11-28 06:00:00 in Brisbane (UTC+10) is 2026-11-27T20:00:00Z.
T0 = 1795809600.0


def put_clip(running: Running, event_id: str, *, camera: str, ts: float, length: float = 10.0, size: int = 5000,
             labels: dict[str, float] | None = None, fired: str | None = None, still: bool = True) -> bytes:
    share = running.share
    body = hashlib.sha256(event_id.encode()).digest() * (size // 32 + 1)
    body = body[:size]
    rel = f"clips/{camera}/{event_id}.mp4"
    (share / rel).parent.mkdir(parents=True, exist_ok=True)
    (share / rel).write_bytes(body)
    db = running.hub.db
    cur = db.execute(
        "INSERT INTO clips (volume, src_path, size, state, part_name, camera_id, duration_s, rel_path, sha256, created_at) "
        "VALUES ('V', ?, ?, 'complete', 'p', ?, ?, ?, ?, ?)",
        (f"src/{event_id}", size, camera, length, rel, hashlib.sha256(body).hexdigest(), time.time()),
    )
    db.execute(
        "INSERT INTO events (id, ts, end_ts, created_at, kind, source, camera_id, clip_id, severity, thumb, data) "
        "VALUES (?, ?, ?, ?, 'motion', 'clip', ?, ?, 'detection', 1, '{}')",
        (event_id, ts, ts + length, time.time(), camera, cur.lastrowid),
    )
    (share / "thumbs").mkdir(parents=True, exist_ok=True)
    (share / "thumbs" / f"{event_id}.webp").write_bytes(b"RIFFthumb" + event_id.encode())
    if still:
        srel = f"stills/{camera}/{event_id}_1.jpg"
        (share / srel).parent.mkdir(parents=True, exist_ok=True)
        (share / srel).write_bytes(b"\xff\xd8still" + event_id.encode())
        db.execute(
            "INSERT INTO stills (id, camera_id, event_id, clip_id, source, role, t_s, taken_at, rel_path, bytes, created_at) "
            "VALUES (?, ?, ?, ?, 'clip', 'best', 1.0, ?, ?, 10, ?)",
            (f"st_{event_id}", camera, event_id, cur.lastrowid, ts, srel, time.time()),
        )
    for label, score in (labels or {}).items():
        db.execute("INSERT INTO event_labels (event_id, label, score, frames) VALUES (?, ?, ?, 2)", (event_id, label, score))
    if fired:
        db.execute(
            "INSERT INTO alerts (event_id, rule_id, camera_id, ts, created_at, fired, title) VALUES (?, 'r', ?, ?, ?, 1, ?)",
            (event_id, camera, ts, ts, fired),
        )
    return body


@pytest.fixture
async def filled(running: Running) -> Running:
    running.trust_proxy()
    running.hub.config.patch({"system": {"cameras": [
        {"id": "front", "name": "Front door", "order": 1},
        {"id": "side", "name": "Side", "order": 2},
        {"id": "doorbell", "name": "Doorbell", "type": "doorbell", "order": 3},
    ]}}, if_match=None, actor="test")
    put_clip(running, "e1", camera="front", ts=T0 + 3723, labels={"person": 0.91}, fired="Person at Front door")  # 07:02:03
    put_clip(running, "e2", camera="front", ts=T0 + 3723, size=7000)  # the same second: gets _2
    put_clip(running, "e3", camera="side", ts=T0 + 7200, labels={"vehicle": 0.6, "person": 0.4})
    put_clip(running, "late", camera="side", ts=T0 + 6 * 3600 + 1)  # after the range
    running.hub.db.execute(
        "INSERT INTO events (id, ts, created_at, kind, source, camera_id, severity, data) VALUES ('press', ?, ?, 'doorbell', 'push', 'doorbell', 'detection', ?)",
        (T0 + 600, time.time(), dumps({})),
    )
    return running


RANGE = {"from": str(T0), "to": str(T0 + 6 * 3600)}


async def test_the_plan_lists_files_with_sizes_hashes_and_totals(filled):
    async with filled.web_client(role="admin") as web:
        body = (await web.get("/api/v1/export/plan", params=RANGE)).json()
    paths = [f["path"] for f in body["files"]]
    assert paths == [
        "front/2026-11-28/07-02-03_person.mp4", "front/2026-11-28/07-02-03_person.webp",
        "front/2026-11-28/07-02-03_movement.mp4", "front/2026-11-28/07-02-03_movement.webp",
        "side/2026-11-28/08-00-00_vehicle.mp4", "side/2026-11-28/08-00-00_vehicle.webp",
        "export.csv", "index.html",
    ]
    clip = body["files"][0]
    assert clip["kind"] == "clip" and clip["size"] == 5000 and clip["event"] == "e1" and clip["url"] == "/api/v1/events/e1/clip"
    assert clip["sha256"] == hashlib.sha256((filled.share / "clips/front/e1.mp4").read_bytes()).hexdigest()
    assert (body["clips"], body["presses"], body["missing"], body["stills"]) == (3, 1, 0, False)
    assert body["clip_bytes"] == 5000 + 7000 + 5000
    assert body["total_bytes"] == sum(f["size"] for f in body["files"])
    assert body["cap_bytes"] == 50 * 1024**3 and body["confirm_bytes"] == 5 * 1024**3 and body["over_cap"] is False
    assert body["cameras"] == ["front", "side", "doorbell"] and body["meta"] is None


async def test_cameras_filter_stills_and_meta(filled):
    async with filled.web_client(role="admin") as web:
        body = (await web.get("/api/v1/export/plan", params={**RANGE, "camera": "side", "stills": "true", "meta": "true"})).json()
    assert [f["path"] for f in body["files"]] == [
        "side/2026-11-28/08-00-00_vehicle.mp4", "side/2026-11-28/08-00-00_vehicle.webp", "side/2026-11-28/08-00-00_vehicle.jpg",
        "export.csv", "index.html",
    ]
    assert body["files"][2]["url"] == "/api/v1/stills/st_e3"
    assert set(body["meta"]) == {"export.csv", "index.html"}
    assert "vehicle 60%, person 40%" in body["meta"]["export.csv"]
    assert '<video controls preload="none" poster="side/2026-11-28/08-00-00_vehicle.webp" src="side/2026-11-28/08-00-00_vehicle.mp4">' in body["meta"]["index.html"]


async def test_the_zip_holds_the_files_the_csv_and_the_page(filled):
    async with filled.web_client(role="admin", user="alex") as web:
        res = await web.get("/api/v1/export.zip", params=RANGE)
    assert res.status_code == 200 and res.headers["content-type"] == "application/zip"
    assert 'filename="blink-export_2026-11-28_0600_to_2026-11-28_1200.zip"' in res.headers["content-disposition"]
    zf = zipfile.ZipFile(io.BytesIO(res.content))
    assert zf.testzip() is None
    infos = {i.filename: i for i in zf.infolist()}
    assert set(infos) >= {"front/2026-11-28/07-02-03_person.mp4", "front/2026-11-28/07-02-03_movement.mp4", "export.csv", "index.html"}
    assert all(i.compress_type == zipfile.ZIP_STORED for i in infos.values())
    data = zf.read("front/2026-11-28/07-02-03_movement.mp4")
    assert len(data) == 7000 and data == (filled.share / "clips/front/e2.mp4").read_bytes()

    rows = list(csv.DictReader(io.StringIO(zf.read("export.csv").decode("utf-8-sig"))))
    assert [(r["camera"], r["what"], r["file"]) for r in rows] == [
        ("front", "person", "front/2026-11-28/07-02-03_person.mp4"),
        ("front", "movement", "front/2026-11-28/07-02-03_movement.mp4"),
        ("side", "vehicle", "side/2026-11-28/08-00-00_vehicle.mp4"),
        ("doorbell", "doorbell", ""),
    ]
    first = rows[0]
    assert first["start"] == "2026-11-28T07:02:03+10:00" and first["length_s"] == "10.0"
    assert first["alert"] == "Person at Front door" and first["labels"] == "person 91%" and first["camera_name"] == "Front door"
    assert first["sha256"] == hashlib.sha256(zf.read(first["file"])).hexdigest()

    page = zf.read("index.html").decode()
    assert "<title>Blink export 2026-11-28 06:00</title>" in page and 'href="#front"' in page and "Doorbell press" in page
    assert "http" not in page.replace("https://", "").split("<style>")[0]  # nothing loaded from elsewhere

    # The export is in the hub's log: who, range, cameras, count, bytes.
    row = filled.hub.db.one("SELECT message, data FROM events WHERE kind='system' AND code='export'")
    assert "alex exported 3 clips" in row["message"]
    import json
    data = json.loads(row["data"])
    assert (data["who"], data["via"], data["clips"], data["cameras"]) == ("alex", "zip", 3, ["front", "side", "doorbell"])
    assert data["bytes"] == sum(i.file_size for i in zf.infolist())


async def test_zip64_members_are_readable(filled, monkeypatch):
    # A member over the ZIP64 limit, without writing 4 GB: lower the limit.
    monkeypatch.setattr(zipfile, "ZIP64_LIMIT", 1000)
    async with filled.web_client(role="admin") as web:
        res = await web.get("/api/v1/export.zip", params={**RANGE, "camera": "front"})
    zf = zipfile.ZipFile(io.BytesIO(res.content))
    info = zf.getinfo("front/2026-11-28/07-02-03_movement.mp4")
    assert b"\x01\x00" in info.extra[:2]  # the ZIP64 extra field
    assert zf.read(info) == (filled.share / "clips/front/e2.mp4").read_bytes()


async def test_the_cap_and_the_roles(filled):
    filled.hub.config.patch({"system": {"export": {"max_gb": 0.00001}}}, if_match=None, actor="test")  # about 10 KB
    async with filled.web_client(role="admin") as web:
        plan = (await web.get("/api/v1/export/plan", params=RANGE)).json()
        assert plan["over_cap"] is True and plan["cap_bytes"] == int(0.00001 * 1024**3)
        res = await web.get("/api/v1/export.zip", params=RANGE)
        assert (res.status_code, res.json()["error"]) == (413, "export_too_big")
        assert (await web.get("/api/v1/export.zip", params={"from": str(T0)})).json()["error"] == "bad_range"
        assert (await web.get("/api/v1/export/plan", params={"from": str(T0), "to": str(T0 + 32 * 86400)})).status_code == 400
    async with filled.web_client(role="viewer") as web:
        for path in ("/api/v1/export/plan", "/api/v1/export.zip"):
            res = await web.get(path, params=RANGE)
            assert (res.status_code, res.json()["error"]) == (403, "export_not_allowed")
        assert (await web.post("/api/v1/export/log", json={"since": T0, "until": T0 + 60, "cameras": [], "files": 0, "bytes": 0, "written": 0, "finished": True})).status_code == 403
    assert exporter.can_export("admin") and not exporter.can_export("viewer")


async def test_a_folder_export_is_logged(filled):
    async with filled.web_client(role="admin", user="kent") as web:
        res = await web.post("/api/v1/export/log", json={"since": T0, "until": T0 + 3600, "cameras": ["front"], "files": 4,
                                                          "bytes": 12000, "written": 3, "finished": False})
        assert res.status_code == 204
        assert (await web.post("/api/v1/export/log", json={"since": T0})).status_code == 422
    row = filled.hub.db.one("SELECT message FROM events WHERE code='export'")
    assert "kent exported 3 of 4 files" in row["message"] and "stopped before the end" in row["message"]


async def test_a_clip_gone_from_the_share_is_counted_not_exported(filled):
    (filled.share / "clips/side/e3.mp4").unlink()
    async with filled.web_client(role="admin") as web:
        body = (await web.get("/api/v1/export/plan", params=RANGE)).json()
    assert body["missing"] == 1 and body["clips"] == 2


def test_the_contract_types_the_plan():
    spec = yaml.safe_load(export_contract.render()["web-api.openapi.yaml"])
    op = spec["paths"]["/api/v1/export/plan"]["get"]
    assert op["responses"]["200"]["content"]["application/json"]["schema"] == {"$ref": "#/components/schemas/ExportPlan"}
    assert "/api/v1/export.zip" in spec["paths"] and "/api/v1/export/log" in spec["paths"]
    assert {"path", "kind", "size", "sha256", "url"} <= set(spec["components"]["schemas"]["ExportFile"]["properties"])
