#!/usr/bin/env python3
"""Write-verify through the emulated USB drive, from the PC (spike S1 integrity test).

This is the test that decides whether CONFIG_TINYUSB_MSC_ASYNC_IO may stay on: the data
travels PC -> USB high-speed -> esp_tinyusb -> SD card and back. (The device-side
"sd writetest" exercises the card and the SDMMC controller only.)

    python usb_write_verify.py write  E:\\ --mb 10240
        ... eject the drive in Windows, then on the device console:  usb cycle 5
        ... wait until the drive letter is back
    python usb_write_verify.py verify E:\\
    python usb_write_verify.py clean  E:\\

The eject + re-attach between "write" and "verify" matters: without it the PC answers the
verify from its own file cache and the card is never read.

The drive must already carry a filesystem (format it on the PC first; the test card is a
scratch card). Files go into the folder s1verify/ and are named after the seed, file size
and index, so "verify" needs no other information. Each 1 MiB block is filled from a
generator seeded with (seed, file index, block index): a block that lands in the wrong
place, or is lost, never verifies.

Standard library only; Python 3.9 or newer.
"""

import argparse
import os
import random
import re
import shutil
import sys
import time

FOLDER = "s1verify"
BLOCK = 1024 * 1024
NAME_RE = re.compile(r"^s1v_([0-9a-f]{8})_(\d+)_(\d+)\.bin$")


def block_bytes(seed, file_index, block_index, length=BLOCK):
    rng = random.Random((seed << 40) ^ (file_index << 20) ^ block_index)
    return rng.randbytes(length)


def fmt_rate(nbytes, seconds):
    return "%.2f MB/s" % (nbytes / 1048576 / seconds) if seconds > 0 else "-"


def cmd_write(args):
    target = os.path.join(args.drive, FOLDER)
    os.makedirs(target, exist_ok=True)
    total = args.mb * BLOCK
    free = shutil.disk_usage(args.drive).free
    if total > free - 16 * BLOCK:
        print("not enough free space: %d MB wanted, %d MB free" % (args.mb, free // BLOCK))
        return 2
    file_blocks = args.file_mb
    n_files = (args.mb + file_blocks - 1) // file_blocks
    print("writing %d MB as %d file(s) of up to %d MB into %s (seed %08x)"
          % (args.mb, n_files, file_blocks, target, args.seed))
    written = 0
    start = time.monotonic()
    last = start
    for fi in range(n_files):
        blocks = min(file_blocks, args.mb - fi * file_blocks)
        name = "s1v_%08x_%d_%d.bin" % (args.seed, blocks, fi)
        path = os.path.join(target, name)
        with open(path, "wb", buffering=0) as f:
            for bi in range(blocks):
                f.write(block_bytes(args.seed, fi, bi))
                written += BLOCK
                now = time.monotonic()
                if now - last >= 5:
                    last = now
                    print("  %6d / %d MB  %s" % (written // BLOCK, args.mb, fmt_rate(written, now - start)), flush=True)
            f.flush()
            os.fsync(f.fileno())
    elapsed = time.monotonic() - start
    print("WRITE DONE: %d MB in %.1f s = %s (includes the final flush of every file)"
          % (written // BLOCK, elapsed, fmt_rate(written, elapsed)))
    print()
    print("Next: 1. eject the drive in Windows (\"Safely Remove\") and note what the device console shows;")
    print("      2. on the device: usb cycle 5      3. wait for the drive letter;")
    print("      4. python usb_write_verify.py verify %s" % args.drive)
    return 0


def cmd_verify(args):
    target = os.path.join(args.drive, FOLDER)
    if not os.path.isdir(target):
        print("no %s folder on %s: nothing to verify" % (FOLDER, args.drive))
        return 2
    files = []
    for name in os.listdir(target):
        m = NAME_RE.match(name)
        if m:
            files.append((int(m.group(3)), int(m.group(1), 16), int(m.group(2)), name))
    files.sort()
    if not files:
        print("no test files in %s" % target)
        return 2
    indexes = [f[0] for f in files]
    missing = sorted(set(range(max(indexes) + 1)) - set(indexes))

    checked = 0
    bad_blocks = 0
    bad_sectors = 0
    bad_files = 0
    shown = 0
    start = time.monotonic()
    last = start
    for fi, seed, blocks, name in files:
        path = os.path.join(target, name)
        size = os.path.getsize(path)
        file_bad = False
        if size != blocks * BLOCK:
            print("SIZE MISMATCH %s: %d bytes, expected %d" % (name, size, blocks * BLOCK))
            file_bad = True
        try:
            with open(path, "rb", buffering=0) as f:
                for bi in range(blocks):
                    data = f.read(BLOCK)
                    want = block_bytes(seed, fi, bi)
                    checked += len(data)
                    if data != want:
                        file_bad = True
                        bad_blocks += 1
                        sectors = [s for s in range(0, BLOCK, 512) if data[s:s + 512] != want[s:s + 512]]
                        bad_sectors += len(sectors)
                        if shown < 20:
                            shown += 1
                            first = sectors[0] if sectors else 0
                            off = next((i for i in range(first, min(first + 512, len(data)))
                                        if data[i] != want[i]), first)
                            got = data[off] if off < len(data) else None
                            print("MISMATCH %s block %d: %d bad 512-byte sector(s); first at file offset %d "
                                  "(read %s, expected %02x)%s"
                                  % (name, bi, len(sectors), bi * BLOCK + off,
                                     "%02x" % got if got is not None else "nothing",
                                     want[off], "; short read" if len(data) != BLOCK else ""))
                    now = time.monotonic()
                    if now - last >= 5:
                        last = now
                        print("  %6d MB checked  %s" % (checked // BLOCK, fmt_rate(checked, now - start)), flush=True)
        except OSError as exc:
            print("READ ERROR %s: %s" % (name, exc))
            file_bad = True
        if file_bad:
            bad_files += 1
    elapsed = time.monotonic() - start
    ok = bad_files == 0 and not missing
    print("VERIFY %s: %d file(s), %d MB in %.1f s = %s; bad files %d, bad 1 MiB blocks %d, "
          "bad sectors %d, missing files %s"
          % ("PASS" if ok else "FAIL", len(files), checked // BLOCK, elapsed, fmt_rate(checked, elapsed),
             bad_files, bad_blocks, bad_sectors, missing if missing else "none"))
    if elapsed > 0 and checked / 1048576 / elapsed > 60:
        print("NOTE: faster than a high-speed USB drive on this board can be. The PC probably answered")
        print("      from its cache: eject, run \"usb cycle 5\" on the device, and verify again.")
    return 0 if ok else 1


def cmd_clean(args):
    target = os.path.join(args.drive, FOLDER)
    if os.path.isdir(target):
        shutil.rmtree(target)
        print("removed %s" % target)
    else:
        print("nothing to remove")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    w = sub.add_parser("write", help="write the test files")
    w.add_argument("drive", help="drive letter or mount point of the emulated drive, e.g. E:\\")
    w.add_argument("--mb", type=int, default=1024, help="megabytes to write (S1 asks for 10240)")
    w.add_argument("--file-mb", type=int, default=256, help="megabytes per file")
    w.add_argument("--seed", type=lambda s: int(s, 0) & 0xFFFFFFFF, default=0x51D5CA4D)
    w.set_defaults(func=cmd_write)
    v = sub.add_parser("verify", help="read the test files back and compare")
    v.add_argument("drive")
    v.set_defaults(func=cmd_verify)
    c = sub.add_parser("clean", help="delete the test folder")
    c.add_argument("drive")
    c.set_defaults(func=cmd_clean)
    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
