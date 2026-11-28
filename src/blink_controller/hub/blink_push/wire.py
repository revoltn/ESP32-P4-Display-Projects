"""The pipe between the hub and the push child: a 4-byte big-endian length and a JSON document.

The same framing as ``blink_hub/detect_worker.py``. The child writes on its stdout (its real stdout is
duplicated first and fd 1 is pointed at stderr, so a library that prints cannot corrupt the stream);
the hub writes on the child's stdin. When the hub dies the child's stdin closes and it exits.
"""

from __future__ import annotations

import json
import struct
from typing import Any, BinaryIO

MAX_FRAME_BYTES = 1 << 20


def write_message(out: BinaryIO, doc: dict[str, Any]) -> None:
    data = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    out.write(struct.pack(">I", len(data)) + data)
    out.flush()


def read_message(inp: BinaryIO) -> dict[str, Any] | None:
    """The next document, or None at end of stream. A bad length or document raises ValueError."""
    head = inp.read(4)
    if len(head) < 4:
        return None
    (size,) = struct.unpack(">I", head)
    if size > MAX_FRAME_BYTES:
        raise ValueError(f"message of {size} bytes")
    body = inp.read(size)
    if len(body) < size:
        return None
    doc = json.loads(body.decode("utf-8"))
    if not isinstance(doc, dict):
        raise ValueError("message is not an object")
    return doc
