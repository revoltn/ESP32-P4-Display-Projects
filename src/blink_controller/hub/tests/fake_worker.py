"""A stand-in for the detector's child process: speaks the worker's wire protocol, loads no model.

    python fake_worker.py <mode> [state-file]

``ok``        answers every request with one person
``crash``     exits at the first request (once, when a state file is given; afterwards it behaves as ``ok``)
``hang``      never answers the first request (once, with a state file)
``garbage``   answers with something that is not a message
``no_opencv`` says it cannot start for lack of OpenCV
``slow``      answers after 0.3 s
"""

from __future__ import annotations

import os
import sys
import time
from pathlib import Path

from blink_hub.detect_worker import read_message, write_message

mode = sys.argv[1]
state = Path(sys.argv[2]) if len(sys.argv) > 2 else None
out = os.fdopen(os.dup(1), "wb")
os.dup2(2, 1)
inp = sys.stdin.buffer

if mode == "no_opencv":
    write_message(out, {"ready": False, "code": "no_opencv", "error": "OpenCV is not installed: test"})
    sys.exit(3)
write_message(out, {"ready": True, "name": "fake", "opencv": "0.0"})

first_time = state is not None and not state.exists()
while True:
    msg = read_message(inp)
    if msg is None or msg.get("op") == "quit":
        break
    if mode in ("crash", "hang") and (state is None or first_time):
        if state is not None:
            state.write_text("seen")
        if mode == "crash":
            os._exit(9)
        time.sleep(3600)
    if mode == "garbage":
        out.write(b"\x00\x00\x00\x05hello")
        out.flush()
        continue
    if mode == "slow":
        time.sleep(0.3)
    write_message(out, {"ok": True, "dets": [["person", "person", 0.9, [0.4, 0.2, 0.2, 0.6]]]})
