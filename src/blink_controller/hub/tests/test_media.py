"""Stills from clips, thumbnails and the renditions a display can decode in hardware."""

from __future__ import annotations

import io
from pathlib import Path

import pytest
from PIL import Image

from blink_hub import media
from blink_hub.media import MediaError, choose_frames, jpeg_structure, render

from conftest import Running

RED = (230, 20, 20)


def make_picture(path: Path, size=(1280, 720), marker=200) -> Path:
    """A grey 16:9 picture with a red square in its top-left corner, to see where a corner ends up."""
    im = Image.new("RGB", size, (120, 120, 120))
    im.paste(Image.new("RGB", (marker, marker), RED), (0, 0))
    im.save(path, "JPEG", quality=92)
    return path


def is_red(pixel) -> bool:
    r, g, b = pixel[:3]
    return r > 180 and g < 80 and b < 80


def assert_display_jpeg(data: bytes, width: int, height: int) -> None:
    """What the ESP32-P4's hardware decoder needs (technical approach 3.7 and 3.8)."""
    info = jpeg_structure(data)
    assert info["sof"] == 0xC0, "baseline sequential (SOF0)"
    assert (info["width"], info["height"]) == (width, height)
    assert info["sampling"] == [(2, 2), (1, 1), (1, 1)], "YCbCr 4:2:0"
    assert info["dht"] >= 1, "Huffman tables in the file"
    assert not info["dri"], "no restart interval"
    assert not info["exif"] and not info["comment"], "no EXIF, no comment"


# ---- choosing frames ---------------------------------------------------------------------------------


def test_first_frame_plus_the_least_similar_ones_up_to_the_maximum():
    scores = [0.0, 0.01, 0.30, 0.002, 0.12, 0.25, 0.05]
    chosen, best = choose_frames(scores, 4)
    assert chosen == [0, 2, 4, 5] and best == 2


def test_repeated_frames_are_not_kept():
    chosen, best = choose_frames([0.0, 0.001, 0.0, 0.003], 4)
    assert chosen == [0] and best == 0


def test_ssim_of_a_picture_with_itself_is_one_and_differs_otherwise(tmp_path):
    a = make_picture(tmp_path / "a.jpg")
    b = tmp_path / "b.jpg"
    Image.new("RGB", (1280, 720), (15, 15, 15)).save(b)  # SSIM works on luminance: make it differ
    assert media.ssim(media._gray(a), media._gray(a)) == pytest.approx(1.0)
    assert media.ssim(media._gray(a), media._gray(b)) < 0.9


# ---- renditions ----------------------------------------------------------------------------------------


def test_tile_rendition_is_a_baseline_420_jpeg_of_the_asked_size(tmp_path):
    src = make_picture(tmp_path / "s.jpg")
    data = render(src, width=640, height=360, fit="cover", quality=80)
    assert_display_jpeg(data, 640, 360)


def test_exif_in_the_source_never_reaches_the_rendition(tmp_path):
    src = tmp_path / "exif.jpg"
    im = Image.new("RGB", (800, 450), (50, 60, 70))
    exif = Image.Exif()
    exif[0x010E] = "a description that must not be passed on"
    im.save(src, "JPEG", exif=exif.tobytes(), comment=b"source comment")
    assert jpeg_structure(src.read_bytes())["exif"]
    assert_display_jpeg(render(src, width=320, height=180), 320, 180)


def test_pre_rotated_live_band_frame_is_800_wide_1120_high_and_turned_counter_clockwise(tmp_path):
    """The landscape picture fitted into 1120x800, letterboxed, then turned 90 degrees counter-clockwise."""
    src = make_picture(tmp_path / "s.jpg")
    data = render(src, width=800, height=1120, fit="contain", rot=90, quality=60)
    assert_display_jpeg(data, 800, 1120)
    im = Image.open(io.BytesIO(data)).convert("RGB")
    # Before turning: 1120x630 picture, 85 px bars top and bottom; the red corner at x 0-175, y 85-260.
    # A counter-clockwise turn moves the top-left corner to the bottom-left.
    assert is_red(im.getpixel((170, 1030)))
    assert not is_red(im.getpixel((630, 90))) and not is_red(im.getpixel((170, 90)))
    assert im.getpixel((20, 560))[0] < 30, "letterbox bar (black) on the left after turning"


# Where the picture's top-left corner ends up: 180 = bottom-right; 270 (a clockwise quarter turn) = top-right.
@pytest.mark.parametrize("rot, corner", [(0, (5, 5)), (180, (635, 355)), (270, (355, 5))])
def test_other_rotations_move_the_corner_where_expected(tmp_path, rot, corner):
    src = make_picture(tmp_path / "s.jpg", marker=300)
    w, h = (640, 360) if rot in (0, 180) else (360, 640)
    data = render(src, width=w, height=h, fit="cover", rot=rot)
    assert_display_jpeg(data, w, h)
    assert is_red(Image.open(io.BytesIO(data)).convert("RGB").getpixel(corner))


def test_inside_never_enlarges_and_contain_pads(tmp_path):
    src = make_picture(tmp_path / "s.jpg", size=(400, 300), marker=50)
    assert Image.open(io.BytesIO(render(src, width=1600, height=1600, fit="inside"))).size == (400, 300)
    assert Image.open(io.BytesIO(render(src, width=1600, height=900, fit="contain"))).size == (1600, 900)
    assert Image.open(io.BytesIO(render(src, width=200, height=None))).size == (200, 150)


def test_bad_requests_are_refused(tmp_path):
    src = make_picture(tmp_path / "s.jpg")
    with pytest.raises(MediaError):
        render(src, width=640, height=360, rot=45)
    with pytest.raises(MediaError):
        render(src, width=8, height=360)
    with pytest.raises(MediaError):
        render(tmp_path / "missing.jpg", width=640, height=360)


# ---- stills from clips, through the hub ---------------------------------------------------------------


async def test_a_filed_clip_gets_stills_a_thumbnail_and_the_latest_picture(running: Running, card):
    clip, outcome = await running.upload(card, "00-10-05_Doorbell_001")  # 6 s, a key frame every second
    await running.hub.pipeline.drain(60)
    event_id = outcome.answer.body["event"]
    db = running.hub.db
    stills = db.all("SELECT * FROM stills WHERE event_id=? ORDER BY t_s", (event_id,))
    assert 2 <= len(stills) <= 4
    roles = [s["role"] for s in stills]
    assert roles[0] in ("first", "best") and roles.count("best") == 1
    clip_rel = Path(outcome.answer.body["path"])
    for n, s in enumerate(stills, start=1):
        # stills/<camera>/YYYY/MM/DD/<clip name>_<n>.jpg, beside the clip's own date folders
        assert s["rel_path"] == f"stills/{clip_rel.parent.relative_to('clips').as_posix()}/{clip_rel.stem}_{n}.jpg"
        assert (running.share / s["rel_path"]).is_file()
        assert s["source"] == "clip" and s["camera_id"] == "doorbell"

    best = next(s for s in stills if s["role"] == "best")
    camera = db.one("SELECT * FROM cameras WHERE id='doorbell'")
    assert camera["latest_still_id"] == best["id"] and camera["latest_source"] == "clip"
    latest = running.share / "stills" / "doorbell" / "latest.jpg"
    assert latest.read_bytes() == (running.share / best["rel_path"]).read_bytes()

    thumb = running.share / "thumbs" / f"{event_id}.webp"
    with Image.open(thumb) as im:
        assert (im.format, im.size) == ("WEBP", (320, 180))
    assert db.scalar("SELECT pipeline FROM clips WHERE event_id=?", (event_id,)) == "done"


async def test_an_older_clip_arriving_later_does_not_replace_the_latest_still(running: Running, card):
    _, newer = await running.upload(card, "00-20-30_Back_Yard_001")
    await running.hub.pipeline.drain(60)
    latest = running.hub.db.scalar("SELECT latest_still_id FROM cameras WHERE id='back_yard'")
    _, older = await running.upload(card, "21-05-10_Back_Yard_001")  # two days earlier, uploaded after
    await running.hub.pipeline.drain(60)
    assert running.hub.db.scalar("SELECT latest_still_id FROM cameras WHERE id='back_yard'") == latest
    assert running.hub.db.scalar("SELECT COUNT(*) FROM stills WHERE event_id=?", (older.answer.body["event"],)) >= 1


async def test_the_display_tile_and_the_rotated_rendition_through_the_device_api(running: Running, card):
    await running.upload(card, "03-15-20_Front_001")
    await running.hub.pipeline.drain(60)
    async with running.device_client() as dev:
        cams = (await dev.get("/api/v1/cameras")).json()["cameras"]
        front = next(c for c in cams if c["id"] == "front")
        assert front["still_etag"] and front["still_source"] == "clip"

        tile = await dev.get("/api/v1/cameras/front/still")  # the defaults are the summary tile
        assert tile.status_code == 200 and tile.headers["content-type"] == "image/jpeg"
        assert tile.headers["etag"] == f'"{front["still_etag"]}"'
        assert_display_jpeg(tile.content, 640, 360)
        assert (await dev.get("/api/v1/cameras/front/still", headers={"If-None-Match": tile.headers["etag"]})).status_code == 304

        band = await dev.get("/api/v1/cameras/front/still", params={"w": 800, "h": 1120, "fit": "contain", "rot": 90, "q": 60})
        assert band.status_code == 200
        assert_display_jpeg(band.content, 800, 1120)
        again = await dev.get("/api/v1/cameras/front/still", params={"w": 800, "h": 1120, "fit": "contain", "rot": 90, "q": 60})
        assert again.content == band.content  # served from the rendition cache

        assert (await dev.get("/api/v1/cameras/front/still", params={"rot": 45})).status_code == 400
        assert (await dev.get("/api/v1/cameras/nobody/still")).status_code == 404
    cached = list((running.hub.settings.cache_dir / "renditions").rglob("*.jpg"))
    assert len(cached) == 2  # one file per distinct rendition


async def test_a_camera_without_stills_answers_404(running: Running, card):
    running.hub.config.patch({"system": {"cameras": [{"id": "garage", "name": "Garage"}]}}, if_match=None, actor="test")
    async with running.device_client() as dev:
        got = await dev.get("/api/v1/cameras/garage/still")
        assert got.status_code == 404 and got.json()["error"] == "no_still"
