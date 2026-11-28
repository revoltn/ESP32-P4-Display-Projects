"""Stills, thumbnails and sized renditions (technical approach 5.4, 3.7, 3.8).

Stills: from each clip the I-frames are decoded; the first is kept, plus the frames least similar to
their predecessor, up to ``stills.max`` (rule C22). The least similar one is the "best" and becomes
the camera's latest still.

Renditions are made on request and cached in the private data folder. For a display they are what
its hardware decoder needs: baseline sequential JPEG, 8-bit, YCbCr 4:2:0, standard Huffman tables in
every file, no restart interval, no EXIF; optionally rotated by the hub.
"""

from __future__ import annotations

import hashlib
import io
import logging
import os
import shutil
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Literal

from PIL import Image

from . import ffmpeg, ids
from .config_models import StillsCfg
from .db import Database
from .settings import Settings

log = logging.getLogger(__name__)

Fit = Literal["cover", "contain", "inside"]
Fmt = Literal["jpeg", "webp"]

MAX_DIMENSION = 4096
THUMB_SIZE = (320, 180)  # 16:9, 180 px high (rule C29)
SSIM_SIZE = (64, 40)
MIN_DISSIMILARITY = 0.005  # below this a frame is a repeat of its predecessor
_BACKGROUND = (0, 0, 0)


class MediaError(Exception):
    pass


# ---- similarity ---------------------------------------------------------------------------------


def _gray(path: Path) -> bytes:
    with Image.open(path) as im:
        return im.convert("L").resize(SSIM_SIZE, Image.Resampling.BILINEAR).tobytes()


def ssim(a: bytes, b: bytes, width: int = SSIM_SIZE[0], height: int = SSIM_SIZE[1], block: int = 8) -> float:
    """Mean structural similarity over non-overlapping blocks of two small grey images (0-1)."""
    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    total, blocks = 0.0, 0
    n = block * block
    for by in range(0, height - block + 1, block):
        for bx in range(0, width - block + 1, block):
            sa = sb = saa = sbb = sab = 0
            for y in range(by, by + block):
                row = y * width
                for x in range(bx, bx + block):
                    pa, pb = a[row + x], b[row + x]
                    sa += pa
                    sb += pb
                    saa += pa * pa
                    sbb += pb * pb
                    sab += pa * pb
            ma, mb = sa / n, sb / n
            va, vb = saa / n - ma * ma, sbb / n - mb * mb
            cov = sab / n - ma * mb
            total += ((2 * ma * mb + c1) * (2 * cov + c2)) / ((ma * ma + mb * mb + c1) * (va + vb + c2))
            blocks += 1
    return max(0.0, min(1.0, total / blocks)) if blocks else 1.0


def choose_frames(scores: list[float], maximum: int) -> tuple[list[int], int]:
    """Pick frame indexes. ``scores[i]`` = dissimilarity of frame i to frame i-1 (scores[0] unused).

    Returns (chosen indexes in time order, index of the best frame).
    """
    if not scores:
        return [], -1
    ranked = sorted(range(1, len(scores)), key=lambda i: (-scores[i], i))
    extra = [i for i in ranked if scores[i] >= MIN_DISSIMILARITY][: max(0, maximum - 1)]
    best = extra[0] if extra else 0
    return sorted([0, *extra]), best


# ---- rendering ----------------------------------------------------------------------------------


def _fit_into(im: Image.Image, box: tuple[int, int], fit: Fit) -> Image.Image:
    bw, bh = box
    iw, ih = im.size
    resample = Image.Resampling.LANCZOS
    if fit == "cover":
        scale = max(bw / iw, bh / ih)
        nw, nh = max(bw, round(iw * scale)), max(bh, round(ih * scale))
        im = im.resize((nw, nh), resample)
        left, top = (nw - bw) // 2, (nh - bh) // 2
        return im.crop((left, top, left + bw, top + bh))
    scale = min(bw / iw, bh / ih)
    if fit == "inside":
        scale = min(scale, 1.0)
        return im.resize((max(1, round(iw * scale)), max(1, round(ih * scale))), resample)
    nw, nh = max(1, min(bw, round(iw * scale))), max(1, min(bh, round(ih * scale)))
    im = im.resize((nw, nh), resample)
    canvas = Image.new("RGB", (bw, bh), _BACKGROUND)
    canvas.paste(im, ((bw - nw) // 2, (bh - nh) // 2))
    return canvas


_ROTATIONS = {
    90: Image.Transpose.ROTATE_90,  # counter-clockwise, as PIL defines it
    180: Image.Transpose.ROTATE_180,
    270: Image.Transpose.ROTATE_270,
}


def render(
    source: Path,
    *,
    width: int | None,
    height: int | None,
    fit: Fit = "cover",
    rot: int = 0,
    quality: int = 80,
    fmt: Fmt = "jpeg",
) -> bytes:
    """Scale, fit, rotate and encode one picture.

    ``width`` x ``height`` is the size of the result as delivered, after rotation. With ``rot`` 90
    or 270 the picture is therefore fitted into a ``height`` x ``width`` box first and then turned
    counter-clockwise by ``rot`` degrees. That is the pre-rotated frame a portrait panel showing a
    landscape UI needs (technical approach 3.8).
    """
    if rot not in (0, 90, 180, 270):
        raise MediaError("rot must be 0, 90, 180 or 270")
    for value in (width, height):
        if value is not None and not 16 <= value <= MAX_DIMENSION:
            raise MediaError(f"size must be between 16 and {MAX_DIMENSION}")
    try:
        with Image.open(source) as opened:
            box_w, box_h = (height, width) if rot in (90, 270) else (width, height)
            if box_w and box_h and opened.format == "JPEG":
                opened.draft("RGB", (box_w, box_h))  # decode at a reduced size when shrinking a lot
            im = opened.convert("RGB")
    except (OSError, ValueError) as exc:
        raise MediaError(f"cannot read picture: {exc}") from None

    iw, ih = im.size
    if box_w is None and box_h is None:
        pass
    elif box_w is None:
        im = _fit_into(im, (max(1, round(iw * box_h / ih)), box_h), "cover")
    elif box_h is None:
        im = _fit_into(im, (box_w, max(1, round(ih * box_w / iw))), "cover")
    else:
        im = _fit_into(im, (box_w, box_h), fit)
    if rot:
        im = im.transpose(_ROTATIONS[rot])
    im.info.clear()  # nothing from the source (comments, EXIF, profiles) reaches the output

    out = io.BytesIO()
    if fmt == "webp":
        im.save(out, "WEBP", quality=quality, method=4)
    else:
        im.save(out, "JPEG", quality=quality, subsampling="4:2:0", progressive=False, optimize=False)
    return out.getvalue()


def jpeg_structure(data: bytes) -> dict:
    """Walk a JPEG's segments. Used by the tests and by the contract check for display renditions."""
    info: dict = {"markers": [], "sof": None, "width": 0, "height": 0, "sampling": [], "dht": 0, "dri": False, "exif": False, "comment": False}
    if data[:2] != b"\xff\xd8":
        raise MediaError("not a JPEG")
    pos = 2
    while pos + 4 <= len(data):
        if data[pos] != 0xFF:
            raise MediaError("lost JPEG marker sync")
        marker = data[pos + 1]
        if marker == 0xFF:
            pos += 1
            continue
        length = int.from_bytes(data[pos + 2 : pos + 4], "big")
        body = data[pos + 4 : pos + 2 + length]
        info["markers"].append(marker)
        if 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
            info["sof"] = marker
            info["height"] = int.from_bytes(body[1:3], "big")
            info["width"] = int.from_bytes(body[3:5], "big")
            count = body[5]
            info["sampling"] = [(body[7 + 3 * i] >> 4, body[7 + 3 * i] & 15) for i in range(count)]
        elif marker == 0xC4:
            info["dht"] += 1
        elif marker == 0xDD:
            info["dri"] = True
        elif marker == 0xE1:
            info["exif"] = True
        elif marker == 0xFE:
            info["comment"] = True
        elif marker == 0xDA:
            break
        pos += 2 + length
    return info


# ---- service ------------------------------------------------------------------------------------


@dataclass(frozen=True)
class StillFile:
    id: str
    camera_id: str
    path: Path
    taken_at: float
    source: str


@dataclass(frozen=True)
class ExtractedStill:
    id: str
    role: str
    t_s: float
    score: float
    rel_path: str
    width: int
    height: int
    bytes: int


def still_etag(still_id: str) -> str:
    return hashlib.sha1(still_id.encode("ascii")).hexdigest()[:12]


class MediaService:
    def __init__(self, settings: Settings, db: Database) -> None:
        self.settings = settings
        self.db = db
        self.rendition_dir = settings.cache_dir / "renditions"

    # ---- stills from a clip (blocking; run in a thread) -------------------------------------------

    def extract_stills(self, clip_path: Path, *, camera_id: str, clip_stem: str, day_rel: str, duration_s: float, cfg: StillsCfg) -> list[ExtractedStill]:
        """Write up to ``cfg.max`` stills beside the others for this camera. Returns their records."""
        s = self.settings
        work = Path(tempfile.mkdtemp(prefix="stills-", dir=self._tmp_dir()))
        try:
            files = ffmpeg.extract_keyframes(s.ffmpeg, clip_path, work, cfg.target_width)
            times = ffmpeg.keyframe_times(s.ffprobe, clip_path)
            if len(files) >= 2 or duration_s <= 2.0:
                if len(times) < len(files):
                    step = duration_s / max(len(files), 1)
                    times = [round(i * step, 3) for i in range(len(files))]
                frames = list(zip(files, times))
            else:
                frames = ffmpeg.extract_evenly(s.ffmpeg, clip_path, work / "even", cfg.target_width, duration_s, 8) or list(zip(files, times or [0.0]))
            if not frames:
                raise MediaError("no frame could be decoded")

            grays = [_gray(f) for f, _ in frames]
            scores = [0.0] + [round(1.0 - ssim(grays[i - 1], grays[i]), 5) for i in range(1, len(grays))]
            chosen, best = choose_frames(scores, cfg.max)

            dest_dir = s.stills_dir / day_rel
            dest_dir.mkdir(parents=True, exist_ok=True)
            out: list[ExtractedStill] = []
            for n, index in enumerate(chosen, start=1):
                src, t_s = frames[index]
                dest = dest_dir / f"{clip_stem}_{n}.jpg"
                tmp = dest.with_name(f".{dest.name}.tmp")
                shutil.copyfile(src, tmp)
                os.replace(tmp, dest)
                with Image.open(dest) as im:
                    width, height = im.size
                role = "best" if index == best else ("first" if index == 0 else "extra")
                out.append(
                    ExtractedStill(
                        id=ids.still_id(), role=role, t_s=float(t_s), score=scores[index],
                        rel_path=dest.relative_to(s.share_dir).as_posix(), width=width, height=height,
                        bytes=dest.stat().st_size,
                    )
                )
            return out
        finally:
            shutil.rmtree(work, ignore_errors=True)

    def store_snapshot(self, camera_id: str, jpeg: bytes, timezone: str) -> ExtractedStill:
        """File a snapshot from Blink: ``stills/<camera>/snapshots/<local date>_<time>.jpg``.

        The bytes are checked by decoding them; nothing else (EXIF, comments) is changed.
        """
        from datetime import datetime

        from . import tzrule

        if len(jpeg) > 8 * 1024 * 1024:
            raise MediaError("snapshot larger than 8 MB")
        with Image.open(io.BytesIO(jpeg)) as im:
            if im.format != "JPEG":
                raise MediaError("snapshot is not a JPEG")
            im.load()
            width, height = im.size
        stamp = datetime.now(tzrule.get_zone(timezone)).strftime("%Y-%m-%d_%H-%M-%S")
        dest_dir = self.settings.stills_dir / camera_id / "snapshots"
        dest_dir.mkdir(parents=True, exist_ok=True)
        dest = dest_dir / f"{stamp}.jpg"
        n = 2
        while dest.exists():
            dest = dest_dir / f"{stamp}_{n}.jpg"
            n += 1
        tmp = dest.with_name(f".{dest.name}.tmp")
        tmp.write_bytes(jpeg)
        os.replace(tmp, dest)
        return ExtractedStill(
            id=ids.still_id(), role="best", t_s=0.0, score=0.0,
            rel_path=dest.relative_to(self.settings.share_dir).as_posix(), width=width, height=height, bytes=len(jpeg),
        )

    def write_latest(self, camera_id: str, still_path: Path) -> None:
        """``stills/<camera>/latest.jpg``: a plain copy people can open from the share."""
        dest = self.settings.stills_dir / camera_id / "latest.jpg"
        dest.parent.mkdir(parents=True, exist_ok=True)
        tmp = dest.with_name(".latest.jpg.tmp")
        shutil.copyfile(still_path, tmp)
        for attempt in range(5):
            try:
                os.replace(tmp, dest)
                return
            except PermissionError:  # open in a viewer on Windows
                time.sleep(0.05 * (attempt + 1))
        try:
            tmp.unlink()
        except OSError:
            pass

    def write_thumb(self, event_id: str, still_path: Path) -> bool:
        """``thumbs/<event-id>.webp``: 16:9 crop, 180 px high."""
        try:
            data = render(still_path, width=THUMB_SIZE[0], height=THUMB_SIZE[1], fit="cover", quality=75, fmt="webp")
        except MediaError as exc:
            log.warning("thumbnail for %s failed: %s", event_id, exc)
            return False
        dest = self.thumb_path(event_id)
        dest.parent.mkdir(parents=True, exist_ok=True)
        tmp = dest.with_name(f".{dest.name}.tmp")
        tmp.write_bytes(data)
        os.replace(tmp, dest)
        return True

    def thumb_path(self, event_id: str) -> Path:
        return self.settings.thumbs_dir / f"{event_id}.webp"

    # ---- lookups ----------------------------------------------------------------------------------

    def still(self, still_id: str) -> StillFile | None:
        row = self.db.one("SELECT * FROM stills WHERE id=?", (still_id,))
        if row is None:
            return None
        return StillFile(
            id=row["id"], camera_id=row["camera_id"], path=self.settings.share_dir / row["rel_path"],
            taken_at=row["taken_at"], source=row["source"],
        )

    def latest_still(self, camera_id: str) -> StillFile | None:
        row = self.db.one("SELECT latest_still_id FROM cameras WHERE id=?", (camera_id,))
        if row is None or not row["latest_still_id"]:
            return None
        return self.still(row["latest_still_id"])

    # ---- renditions (blocking; run in a thread) -----------------------------------------------------

    def rendition(self, still: StillFile, *, width: int | None, height: int | None, fit: Fit, rot: int, quality: int, fmt: Fmt) -> Path:
        """Path of the cached rendition, made now if it is not there yet."""
        key = hashlib.sha1(f"{still.id}|{width}|{height}|{fit}|{rot}|{quality}|{fmt}".encode()).hexdigest()
        path = self.rendition_dir / key[:2] / f"{key}.{'webp' if fmt == 'webp' else 'jpg'}"
        if path.exists():
            try:
                os.utime(path)  # mark as recently used for the cache sweep
            except OSError:
                pass
            return path
        if not still.path.exists():
            raise MediaError("the still's file is gone")
        data = render(still.path, width=width, height=height, fit=fit, rot=rot, quality=quality, fmt=fmt)
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(f".{path.name}.{os.getpid()}.{time.monotonic_ns()}.tmp")
        tmp.write_bytes(data)
        try:
            os.replace(tmp, path)
        except PermissionError:
            # Windows only: another request is replacing the same rendition at this moment. Theirs is identical.
            tmp.unlink(missing_ok=True)
            if not path.exists():
                raise
        return path

    def event_still(self, event_id: str) -> StillFile | None:
        """An event's own picture: the detector's best frame, else the best by similarity, else any."""
        row = self.db.one(
            "SELECT id FROM stills WHERE event_id=? ORDER BY CASE role WHEN 'best' THEN 0 WHEN 'first' THEN 1 ELSE 2 END, t_s LIMIT 1",
            (event_id,),
        )
        return None if row is None else self.still(row["id"])

    def alert_image(self, still: StillFile, boxes: list[list[float]], width: int = 1280) -> Path:
        """A copy of ``still`` at most ``width`` px wide with the detection boxes drawn on it (cached). Never changes the original."""
        from PIL import ImageDraw

        key = hashlib.sha1(f"{still.id}|{width}|{boxes}".encode()).hexdigest()
        path = self.rendition_dir / "alerts" / f"{key}.jpg"  # under renditions/, so the cache sweep covers it
        if path.exists():
            return path
        try:
            with Image.open(still.path) as opened:
                im = opened.convert("RGB")
        except (OSError, ValueError) as exc:
            raise MediaError(f"cannot read picture: {exc}") from None
        if im.width > width:
            im = im.resize((width, max(1, round(im.height * width / im.width))), Image.Resampling.LANCZOS)
        draw = ImageDraw.Draw(im)
        line = max(3, im.width // 320)
        for x, y, w, h in boxes:
            draw.rectangle(
                (round(x * im.width), round(y * im.height), round((x + w) * im.width), round((y + h) * im.height)),
                outline=(255, 153, 0), width=line,
            )
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(f".{path.name}.{os.getpid()}.{time.monotonic_ns()}.tmp")
        im.save(tmp, "JPEG", quality=85)
        os.replace(tmp, path)
        return path

    def sweep_cache(self) -> int:
        """Delete the least recently used renditions above the size cap. Returns files removed."""
        cap = self.settings.rendition_cache_mb * 1024 * 1024
        entries = []
        total = 0
        if not self.rendition_dir.exists():
            return 0
        for path in self.rendition_dir.rglob("*"):
            try:
                if path.is_file():
                    stat = path.stat()
                    entries.append((stat.st_mtime, stat.st_size, path))
                    total += stat.st_size
            except OSError:
                continue
        removed = 0
        for _, size, path in sorted(entries):
            if total <= cap * 0.9 or total <= cap and removed == 0:
                break
            try:
                path.unlink()
                total -= size
                removed += 1
            except OSError:
                pass
        return removed

    def _tmp_dir(self) -> Path:
        path = self.settings.cache_dir / "tmp"
        path.mkdir(parents=True, exist_ok=True)
        return path
