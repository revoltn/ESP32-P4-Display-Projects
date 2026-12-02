"""FFmpeg and ffprobe, run as separate programs (technical approach 5.1).

Everything here blocks; callers run it with ``asyncio.to_thread``.
"""

from __future__ import annotations

import json
import logging
import subprocess
from dataclasses import dataclass
from pathlib import Path

log = logging.getLogger(__name__)

PROBE_TIMEOUT_S = 30
EXTRACT_TIMEOUT_S = 120
MAX_CANDIDATE_FRAMES = 60
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


@dataclass(frozen=True)
class Probe:
    ok: bool
    reason: str = ""
    duration_s: float = 0.0
    codec: str = ""
    width: int = 0
    height: int = 0
    has_audio: bool = False
    audio_codec: str = ""
    container: str = ""


def _run(cmd: list[str], timeout: float) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd, capture_output=True, timeout=timeout, stdin=subprocess.DEVNULL, creationflags=_NO_WINDOW
    )


def _tail(raw: bytes, limit: int = 300) -> str:
    text = raw.decode("utf-8", "replace").strip().replace("\r", "")
    return text[-limit:]


def version(program: str) -> str | None:
    """First line of ``<program> -version``, or None when it cannot be run."""
    try:
        done = _run([program, "-version"], 10)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if done.returncode != 0:
        return None
    line = done.stdout.decode("utf-8", "replace").splitlines()[0:1]
    return line[0].strip() if line else None


def probe(ffprobe: str, path: Path) -> Probe:
    """Is this a playable clip? Rule A7: a video stream and a duration above zero."""
    cmd = [
        ffprobe, "-v", "error",
        "-show_entries", "format=duration,format_name:stream=codec_type,codec_name,width,height",
        "-of", "json", str(path),
    ]
    try:
        done = _run(cmd, PROBE_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return Probe(ok=False, reason="ffprobe timed out")
    except OSError as exc:
        # The checker itself is missing: that is the hub's fault, not the clip's.
        raise RuntimeError(f"cannot run {ffprobe}: {exc}") from None
    if done.returncode != 0:
        return Probe(ok=False, reason=_tail(done.stderr) or f"ffprobe exit {done.returncode}")
    try:
        info = json.loads(done.stdout.decode("utf-8", "replace") or "{}")
    except ValueError:
        return Probe(ok=False, reason="ffprobe output unreadable")
    streams = info.get("streams") or []
    video = next((s for s in streams if s.get("codec_type") == "video"), None)
    audio = next((s for s in streams if s.get("codec_type") == "audio"), None)
    fmt = info.get("format") or {}
    try:
        duration = float(fmt.get("duration") or 0)
    except (TypeError, ValueError):
        duration = 0.0
    if video is None:
        return Probe(ok=False, reason="no video stream")
    width, height = int(video.get("width") or 0), int(video.get("height") or 0)
    if width <= 0 or height <= 0:
        return Probe(ok=False, reason="video stream has no picture size")
    if duration <= 0:
        return Probe(ok=False, reason="duration is zero")
    return Probe(
        ok=True,
        duration_s=round(duration, 3),
        codec=str(video.get("codec_name") or ""),
        width=width,
        height=height,
        has_audio=audio is not None,
        audio_codec=str((audio or {}).get("codec_name") or ""),
        container=str(fmt.get("format_name") or ""),
    )


def remux_ts(ffmpeg: str, src: Path, dest: Path, timeout_s: float = 180) -> tuple[bool, str]:
    """A recorded MPEG-TS (H.264 + AAC, live_record.py) rewrapped as an MP4 that plays from its start. No re-encoding.

    Returns (made a file, why not).
    """
    cmd = [
        ffmpeg, "-v", "error", "-nostdin", "-y", "-fflags", "+genpts", "-f", "mpegts", "-i", str(src),
        "-map", "0:v:0", "-map", "0:a:0?", "-c", "copy", "-movflags", "+faststart", "-f", "mp4", str(dest),
    ]
    try:
        done = _run(cmd, timeout_s)
    except subprocess.TimeoutExpired:
        return False, "ffmpeg timed out"
    except OSError as exc:
        return False, f"cannot run {ffmpeg}: {exc}"
    if done.returncode != 0 or not dest.is_file() or dest.stat().st_size == 0:
        return False, _tail(done.stderr) or f"ffmpeg exit {done.returncode}"
    return True, ""


def keyframe_times(ffprobe: str, path: Path) -> list[float]:
    """Presentation times of the I-frames, in seconds."""
    cmd = [
        ffprobe, "-v", "error", "-select_streams", "v:0", "-skip_frame", "nokey",
        "-show_entries", "frame=pts_time", "-of", "csv=p=0", str(path),
    ]
    try:
        done = _run(cmd, EXTRACT_TIMEOUT_S)
    except (OSError, subprocess.TimeoutExpired):
        return []
    if done.returncode != 0:
        return []
    times: list[float] = []
    for line in done.stdout.decode("ascii", "replace").splitlines():
        value = line.strip().strip(",")
        try:
            times.append(float(value))
        except ValueError:
            continue
    return times


def _scale_filter(target_width: int) -> str:
    # Never enlarge; keep the height even.
    return f"scale='min({int(target_width)},iw)':-2"


def extract_keyframes(ffmpeg: str, path: Path, out_dir: Path, target_width: int) -> list[Path]:
    """Decode I-frames only and write them as JPEG files, in order."""
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        ffmpeg, "-v", "error", "-nostdin", "-y", "-skip_frame", "nokey", "-i", str(path),
        "-an", "-fps_mode", "passthrough", "-vf", _scale_filter(target_width),
        "-q:v", "3", "-frames:v", str(MAX_CANDIDATE_FRAMES), str(out_dir / "k%03d.jpg"),
    ]
    done = _run(cmd, EXTRACT_TIMEOUT_S)
    if done.returncode != 0:
        log.warning("ffmpeg keyframes failed for %s: %s", path.name, _tail(done.stderr))
    return sorted(out_dir.glob("k*.jpg"))


def extract_sampled(ffmpeg: str, path: Path, out_dir: Path, width: int, duration_s: float, count: int, timeout_s: float = 60) -> list[Path]:
    """One ffmpeg run: ``count`` frames spread over the clip (the first at 0 s), ``width`` px wide, as JPEG files in order."""
    out_dir.mkdir(parents=True, exist_ok=True)
    rate = count / max(duration_s, 0.04)
    cmd = [
        ffmpeg, "-v", "error", "-nostdin", "-y", "-i", str(path), "-an",
        "-vf", f"fps={rate:.5f},{_scale_filter(width)}",
        "-q:v", "3", "-frames:v", str(count), str(out_dir / "d%03d.jpg"),
    ]
    try:
        done = _run(cmd, timeout_s)
    except subprocess.TimeoutExpired:
        log.warning("ffmpeg sampling timed out for %s", path.name)
        return sorted(out_dir.glob("d*.jpg"))
    if done.returncode != 0:
        log.warning("ffmpeg sampling failed for %s: %s", path.name, _tail(done.stderr))
    return sorted(out_dir.glob("d*.jpg"))


def extract_frame_at(ffmpeg: str, path: Path, dest: Path, t_s: float, target_width: int) -> bool:
    """One frame at ``t_s`` written to ``dest`` (a JPEG). False when ffmpeg produced nothing."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        ffmpeg, "-v", "error", "-nostdin", "-y", "-ss", f"{max(t_s, 0.0):.3f}", "-i", str(path), "-an",
        "-frames:v", "1", "-vf", _scale_filter(target_width), "-q:v", "3", str(dest),
    ]
    try:
        done = _run(cmd, EXTRACT_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return False
    if done.returncode != 0:
        log.warning("ffmpeg frame at %.2fs failed for %s: %s", t_s, path.name, _tail(done.stderr))
    return dest.is_file() and dest.stat().st_size > 0


def extract_evenly(ffmpeg: str, path: Path, out_dir: Path, target_width: int, duration_s: float, count: int) -> list[tuple[Path, float]]:
    """Fallback for clips with a single I-frame: ``count`` frames spread over the clip."""
    out_dir.mkdir(parents=True, exist_ok=True)
    interval = max(duration_s / count, 0.04)
    cmd = [
        ffmpeg, "-v", "error", "-nostdin", "-y", "-i", str(path), "-an",
        "-vf", f"fps=1/{interval:.3f},{_scale_filter(target_width)}",
        "-q:v", "3", "-frames:v", str(count), str(out_dir / "e%03d.jpg"),
    ]
    done = _run(cmd, EXTRACT_TIMEOUT_S)
    if done.returncode != 0:
        log.warning("ffmpeg sampling failed for %s: %s", path.name, _tail(done.stderr))
    files = sorted(out_dir.glob("e*.jpg"))
    return [(f, round(i * interval, 3)) for i, f in enumerate(files)]
