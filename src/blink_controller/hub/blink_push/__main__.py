"""The push child's entry point: ``python -m blink_push --state-dir FOLDER``.

Started by the hub (``blink_hub/push.py``); not meant to be run by hand. It talks to Google only. Its
stdout carries the protocol (``wire.py``); its stderr is the hub container's log, so it logs only the
kind of thing that happened, never a token, an identifier or a payload.
"""

from __future__ import annotations

import argparse
import asyncio
import logging
import os
import sys
import threading
from pathlib import Path
from typing import Any, BinaryIO

from . import PROTOCOL
from .receiver import Receiver
from .state import StateStore
from .wire import read_message, write_message


def _watch_stdin(inp: BinaryIO, loop: asyncio.AbstractEventLoop, stop: asyncio.Event) -> None:
    """The hub talks to the child only to say quit; its death closes the pipe, which means the same."""
    while True:
        try:
            msg = read_message(inp)
        except (OSError, ValueError):
            msg = None
        if msg is None or msg.get("op") == "quit":
            loop.call_soon_threadsafe(stop.set)
            return


async def serve(state_dir: Path, out: BinaryIO, inp: BinaryIO) -> int:
    loop = asyncio.get_running_loop()
    stop = asyncio.Event()
    lock = threading.Lock()

    def emit(doc: dict[str, Any]) -> None:
        with lock:
            try:
                write_message(out, doc)
            except OSError:
                loop.call_soon_threadsafe(stop.set)  # the hub is gone

    threading.Thread(target=_watch_stdin, args=(inp, loop, stop), daemon=True, name="push-stdin").start()
    emit({"t": "hello", "protocol": PROTOCOL})
    receiver = Receiver(StateStore(state_dir), emit)
    receiver.start()
    try:
        await stop.wait()
    finally:
        await receiver.close()
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description="The hub's Blink push child (talks to Google only)")
    parser.add_argument("--state-dir", type=Path, required=True, help="private folder for the child's credentials")
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, stream=sys.stderr, format="push-child %(levelname)s %(message)s")
    # The protocol owns the real stdout; anything a library prints goes to stderr instead.
    out = os.fdopen(os.dup(1), "wb")
    os.dup2(2, 1)
    sys.exit(asyncio.run(serve(args.state_dir, out, sys.stdin.buffer)))


if __name__ == "__main__":
    main()
