#!/usr/bin/env python3
"""Serial console with a log file, for the s1_usb_sd firmware (spikes S1 and S2).

Every line the device prints is shown and appended to the log with the PC's time in front,
so a capture can be fed to trace_analyze.py and lined up with what happened at the bench
(an app action, a cable pulled) by wall-clock time.

Interactive (type commands, Enter sends them; Ctrl+C or "!quit" ends):

    python console_log.py COM4 --log s2_day1.txt

Scripted (send commands one after another, each after the previous prompt came back):

    python console_log.py COM4 --log smoke.txt --reset --send "help" --send "status"

Options:
    --reset         restart the board first (RTS pulse), so the log starts with the boot
    --boot-wait S   in scripted mode, wait up to S seconds for the first prompt (default 15)
    --cmd-timeout S wait up to S seconds for each command's prompt (default 30)
    --linger S      keep logging S seconds after the last scripted command (default 2)

Works on both serial ports of the board: the USB-Serial/JTAG port (no baud rate) and the
CH340 UART (115200). The USB-Serial/JTAG port disappears for a moment when the chip
restarts; the script reopens it by itself.

Needs pyserial (the ESP-IDF Python environment has it; otherwise: pip install pyserial).
"""

import argparse
import datetime
import queue
import re
import sys
import threading
import time

try:
    import serial
except ImportError:  # pragma: no cover
    sys.exit("pyserial is missing: pip install pyserial (or run from the ESP-IDF environment)")

PROMPT = "s1> "
LOG_LINE_RE = re.compile(r"[IWEDV] \(\d+\) ")


class Console:
    def __init__(self, port, baud, log_path, echo=True):
        self.port_name = port
        self.baud = baud
        self.echo = echo
        self.log = open(log_path, "a", encoding="utf-8", newline="\n") if log_path else None
        self.ser = None
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.partial = ""
        self.prompts = queue.Queue()
        self.reader = threading.Thread(target=self._read_loop, daemon=True)

    # ---- port handling
    def _open(self):
        s = serial.Serial()
        s.port = self.port_name
        s.baudrate = self.baud
        s.timeout = 0.1
        # Both lines released: asserting RTS alone resets the chip, DTR alone selects download mode.
        s.dtr = False
        s.rts = False
        s.open()
        return s

    def open(self):
        self.ser = self._open()
        self.reader.start()

    def _set_rts(self, state):
        self.ser.rts = state
        # Windows' usbser.sys (the USB-Serial/JTAG port) only passes a line change on together
        # with DTR: re-apply DTR unchanged, as esptool does.
        self.ser.dtr = self.ser.dtr

    def reset(self):
        """RTS pulse: on the CH340 socket and on USB-Serial/JTAG this restarts the chip normally."""
        with self.lock:
            self.ser.dtr = False
            self._set_rts(True)
            time.sleep(0.2)
            self._set_rts(False)
        self._note("---- reset by RTS pulse ----")

    def send(self, line):
        data = (line + "\n").encode("utf-8")
        for _ in range(50):
            try:
                with self.lock:
                    self.ser.write(data)
                    self.ser.flush()
                return
            except (serial.SerialException, OSError, AttributeError):
                time.sleep(0.2)
        self._note("---- could not send %r: port unavailable ----" % line)

    # ---- output
    def _stamp(self):
        return datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]

    def _note(self, text):
        self._emit_line("# " + text)

    def _emit_line(self, text):
        line = "[%s] %s" % (self._stamp(), text)
        if self.echo:
            print(line, flush=True)
        if self.log:
            self.log.write(line + "\n")
            self.log.flush()

    def _feed(self, chunk):
        self.partial += chunk
        while True:
            nl = self.partial.find("\n")
            if nl < 0:
                break
            line = self.partial[:nl].rstrip("\r")
            self.partial = self.partial[nl + 1:]
            self._emit_line(line)
            # a prompt that a log line from another task ran into ("s1> I (849) ...")
            if line.startswith(PROMPT) and LOG_LINE_RE.match(line[len(PROMPT):]):
                self.prompts.put(time.monotonic())
        # the prompt has no newline after it: report it, then keep the rest
        if self.partial.endswith(PROMPT):
            self.prompts.put(time.monotonic())

    def _read_loop(self):
        while not self.stop.is_set():
            try:
                data = self.ser.read(4096)
            except (serial.SerialException, OSError, TypeError, AttributeError):
                self._note("---- port lost, reopening ----")
                try:
                    self.ser.close()
                except Exception:  # noqa: BLE001
                    pass
                while not self.stop.is_set():
                    time.sleep(0.3)
                    try:
                        with self.lock:
                            self.ser = self._open()
                        self._note("---- port reopened ----")
                        break
                    except (serial.SerialException, OSError):
                        continue
                continue
            if data:
                self._feed(data.decode("utf-8", errors="replace"))

    def wait_prompt(self, timeout):
        try:
            self.prompts.get(timeout=timeout)
            return True
        except queue.Empty:
            return False

    def drain_prompts(self):
        while not self.prompts.empty():
            self.prompts.get_nowait()

    def close(self):
        self.stop.set()
        self.reader.join(timeout=1)
        if self.partial:
            self._emit_line(self.partial)
        try:
            self.ser.close()
        except Exception:  # noqa: BLE001
            pass
        if self.log:
            self.log.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", help="COM4, /dev/ttyACM0, ...")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--log", help="append everything to this file")
    ap.add_argument("--reset", action="store_true", help="restart the board first")
    ap.add_argument("--send", action="append", default=[], help="command to send (repeatable): scripted mode")
    ap.add_argument("--boot-wait", type=float, default=15.0)
    ap.add_argument("--cmd-timeout", type=float, default=30.0)
    ap.add_argument("--linger", type=float, default=2.0)
    args = ap.parse_args()

    con = Console(args.port, args.baud, args.log)
    con.open()
    con._note("---- console_log on %s ----" % args.port)
    if args.reset:
        con.reset()

    try:
        if args.send:
            if not con.wait_prompt(args.boot_wait):
                con.send("")  # an empty line makes the firmware print a fresh prompt
                con.wait_prompt(3)
            for cmd in args.send:
                time.sleep(0.3)
                con.drain_prompts()
                con._note(">>> %s" % cmd)
                con.send(cmd)
                if not con.wait_prompt(args.cmd_timeout):
                    con._note("---- no prompt within %.0f s after %r ----" % (args.cmd_timeout, cmd))
            time.sleep(args.linger)
        else:
            print("# type commands; !quit or Ctrl+C ends", flush=True)
            while True:
                line = sys.stdin.readline()
                if not line or line.strip() == "!quit":
                    break
                con.send(line.rstrip("\r\n"))
    except KeyboardInterrupt:
        pass
    finally:
        con.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
