"""A stand-in for the push child (``python -m blink_push``) that plays a script and never touches a network.

Usage by the tests: ``[sys.executable, fake_push_child.py]`` with the environment variable
``FAKE_PUSH_SCRIPT`` naming a JSON list. Each entry is a message for the hub, or ``{"sleep": seconds}``, or
``{"exit": code}``. In a ``push`` message ``sent_ago`` becomes ``sent`` (now minus that many seconds) and
``received`` is filled in. After the script it waits for the hub's quit (or its stdin closing).
"""

import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from blink_push.wire import read_message, write_message  # noqa: E402


def main() -> int:
    out = os.fdopen(os.dup(1), "wb")
    os.dup2(2, 1)
    Path(os.environ["FAKE_PUSH_SCRIPT"] + ".started").open("a").write("x")
    write_message(out, {"t": "hello", "protocol": 1})
    for item in json.loads(Path(os.environ["FAKE_PUSH_SCRIPT"]).read_text()):
        if "sleep" in item:
            time.sleep(item["sleep"])
            continue
        if "exit" in item:
            return item["exit"]
        if item.get("t") == "push":
            item = dict(item)
            ago = item.pop("sent_ago", None)
            item["sent"] = None if ago is None else time.time() - ago
            item["received"] = time.time()
        write_message(out, item)
    while True:
        try:
            msg = read_message(sys.stdin.buffer)
        except (OSError, ValueError):
            return 0
        if msg is None or msg.get("op") == "quit":
            return 0


if __name__ == "__main__":
    sys.exit(main())
