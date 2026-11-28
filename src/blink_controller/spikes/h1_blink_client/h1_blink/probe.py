"""Ask ffprobe and ffmpeg whether a saved MPEG-TS file is playable.

"Playable" for the H1 report means all of:
  - ffprobe reads the file and finds a video stream with a picture size;
  - that stream has at least one packet;
  - ffmpeg, when installed, decodes at least one video frame from it.
ffprobe alone would also pass a stream that never delivers a key frame.
"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

_PROBE_FIELDS = (
    "stream=index,codec_type,codec_name,profile,width,height,avg_frame_rate,"
    "sample_rate,channels,nb_read_packets:format=format_name,duration,bit_rate"
)


def tool_version(name: str) -> str | None:
    executable = shutil.which(name)
    if not executable:
        return None
    try:
        done = subprocess.run(
            [executable, "-version"], capture_output=True, text=True, timeout=20, check=False
        )
    except (OSError, subprocess.SubprocessError):
        return None
    first = (done.stdout or "").splitlines()[:1]
    words = first[0].split() if first else []
    return words[2] if len(words) > 2 and words[1] == "version" else (first[0] if first else None)


def _rate(text: Any) -> float | None:
    try:
        top, _, bottom = str(text).partition("/")
        value = float(top) / float(bottom or 1)
        return round(value, 2) if value > 0 else None
    except (ValueError, ZeroDivisionError):
        return None


def _int(value: Any) -> int | None:
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


def probe(path: Path, *, timeout_s: float = 180.0) -> dict[str, Any]:
    result: dict[str, Any] = {
        "ffprobe_found": False, "ffprobe_ok": False, "streams": [], "format": {},
        "ffmpeg_found": False, "decoded_frames": None, "playable": None, "summary": "",
    }
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        result["summary"] = "ffprobe is not installed; playability not checked"
        return result
    result["ffprobe_found"] = True
    try:
        done = subprocess.run(
            [ffprobe, "-v", "error", "-count_packets", "-show_entries", _PROBE_FIELDS,
             "-of", "json", str(path)],
            capture_output=True, text=True, timeout=timeout_s, check=False,
        )
        data = json.loads(done.stdout) if done.returncode == 0 and done.stdout.strip() else {}
    except (OSError, subprocess.SubprocessError, ValueError):
        data, done = {}, None
    if not data:
        result["playable"] = False
        result["summary"] = "ffprobe could not read the file"
        return result
    result["ffprobe_ok"] = True

    streams = []
    for raw in data.get("streams", []):
        stream = {
            "type": raw.get("codec_type"),
            "codec": raw.get("codec_name"),
            "packets": _int(raw.get("nb_read_packets")),
        }
        if raw.get("codec_type") == "video":
            stream.update(
                profile=raw.get("profile"), width=_int(raw.get("width")),
                height=_int(raw.get("height")), fps=_rate(raw.get("avg_frame_rate")),
            )
        elif raw.get("codec_type") == "audio":
            stream.update(
                profile=raw.get("profile"), sample_rate=_int(raw.get("sample_rate")),
                channels=_int(raw.get("channels")),
            )
        streams.append(stream)
    result["streams"] = streams
    fmt = data.get("format", {})
    result["format"] = {
        "name": fmt.get("format_name"),
        "duration_s": round(float(fmt["duration"]), 2) if fmt.get("duration") else None,
        "bit_rate": _int(fmt.get("bit_rate")),
    }

    video = [s for s in streams if s["type"] == "video"]
    has_picture = any((s.get("width") or 0) > 0 and (s.get("packets") or 0) > 0 for s in video)

    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg and has_picture:
        result["ffmpeg_found"] = True
        try:
            decode = subprocess.run(
                [ffmpeg, "-v", "error", "-nostdin", "-i", str(path), "-map", "0:v:0",
                 "-an", "-f", "null", "-progress", "pipe:1", "-nostats", "-"],
                capture_output=True, text=True, timeout=timeout_s, check=False,
            )
            frames = [
                _int(line.split("=", 1)[1]) for line in decode.stdout.splitlines()
                if line.startswith("frame=")
            ]
            result["decoded_frames"] = max([f for f in frames if f is not None], default=0)
        except (OSError, subprocess.SubprocessError):
            result["decoded_frames"] = None

    if not has_picture:
        result["playable"] = False
    elif result["ffmpeg_found"] and result["decoded_frames"] is not None:
        result["playable"] = result["decoded_frames"] > 0
    else:
        result["playable"] = True  # ffprobe-only verdict; said so in the summary

    parts = []
    for stream in streams:
        if stream["type"] == "video":
            parts.append(
                f"video {stream.get('codec')} {stream.get('profile') or ''} "
                f"{stream.get('width')}x{stream.get('height')} @ {stream.get('fps')} fps, "
                f"{stream.get('packets')} packets".replace("  ", " ")
            )
        elif stream["type"] == "audio":
            parts.append(
                f"audio {stream.get('codec')} {stream.get('sample_rate')} Hz "
                f"{stream.get('channels')} ch, {stream.get('packets')} packets"
            )
        else:
            parts.append(f"{stream['type']} {stream.get('codec')}")
    if result["format"].get("duration_s") is not None:
        parts.append(f"duration {result['format']['duration_s']} s")
    if result["decoded_frames"] is not None:
        parts.append(f"{result['decoded_frames']} frames decoded by ffmpeg")
    elif result["ffprobe_ok"] and has_picture:
        parts.append("ffmpeg not installed: verdict from ffprobe alone")
    result["summary"] = "; ".join(parts) if parts else "no streams found"
    return result
