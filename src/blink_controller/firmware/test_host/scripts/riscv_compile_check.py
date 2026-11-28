#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile blink_core (and the fatfs copy) with the ESP-IDF RISC-V toolchain. Object files only.

    python firmware/test_host/scripts/riscv_compile_check.py --out <scratch dir>
        [--gcc <riscv32-esp-elf-gcc>] [--idf-build <an ESP32-P4 build folder of another project>]

Part 1, always: every blink_core source with -std=gnu11 -Wall -Wextra -Werror -Wshadow -O2 and
the ESP32-P4 target flags, for BC_CARD_WRITE=0 and =1. FatFs's headers come from the fatfs copy,
sdkconfig.h from test_host/shim (the planned FatFs options); diskio_impl.h's esp_err.h from the
shim too.

Part 2, with --idf-build: the compile commands of an existing ESP32-P4 build
(compile_commands.json, for example src/bedside_clock/build_jc8012p4a1c_mww) are replayed for
the ten sources of the fatfs component, pointed at this project's copy, and for blink_core with
the flags ESP-IDF uses for fatfs's ff.c. That build's sdkconfig.h is copied and given the FatFs
options this project needs (long names on the heap, UTF-8, 3 volumes, 512-byte WL sectors). The
build folder itself and the ESP-IDF install are only read.

Exit status 0 when everything compiled without a warning in blink_core.
"""

from __future__ import annotations

import argparse
import json
import re
import shlex
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TEST_HOST = HERE.parent
FIRMWARE = TEST_HOST.parent
CORE = FIRMWARE / "components" / "blink_core"
FATFS = FIRMWARE / "components" / "fatfs"
DEFAULT_GCC = Path.home() / ".espressif/tools/riscv32-esp-elf/esp-14.2.0_20260121/riscv32-esp-elf/bin/riscv32-esp-elf-gcc.exe"
TARGET = ["-march=rv32imafc_zicsr_zifencei_xesppie", "-mabi=ilp32f"]


def core_sources() -> list[Path]:
    return sorted((CORE / "src").glob("*.c")) + [CORE / "port" / "esp_idf" / "bc_fatfs_idf.c"]


def run(cmd: list[str]) -> tuple[bool, str]:
    p = subprocess.run(cmd, capture_output=True, text=True)
    return p.returncode == 0, (p.stdout + p.stderr).strip()


def part1(gcc: Path, out: Path) -> bool:
    ok_all = True
    flags = TARGET + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wshadow", "-O2",
                      "-ffunction-sections", "-fdata-sections"]
    incs = [CORE / "include", CORE / "port" / "esp_idf", TEST_HOST / "shim", FATFS / "src", FATFS / "diskio"]
    for cw in (0, 1):
        objdir = out / f"plain_cw{cw}"
        objdir.mkdir(parents=True, exist_ok=True)
        objs = []
        for src in core_sources():
            obj = objdir / (src.stem + ".o")
            cmd = [str(gcc), *flags, f"-DBC_CARD_WRITE={cw}", *[f"-I{i}" for i in incs], "-c", str(src), "-o", str(obj)]
            ok, msg = run(cmd)
            ok_all &= ok
            print(f"  [{'ok' if ok else 'FAIL'}] BC_CARD_WRITE={cw} {src.name}" + (f"\n{msg}" if msg else ""))
            objs.append(obj)
        size = Path(str(gcc).replace("-gcc", "-size"))
        if size.is_file() and all(o.is_file() for o in objs):
            ok, msg = run([str(size), "-t", *map(str, objs)])
            total = msg.strip().splitlines()[-1] if msg else ""
            print(f"  size (text data bss dec) BC_CARD_WRITE={cw}: {' '.join(total.split()[:4])}")
    return ok_all


def patched_sdkconfig(src: Path, dst_dir: Path) -> None:
    text = src.read_text(encoding="utf-8")
    drop = ("CONFIG_FATFS_LFN_NONE", "CONFIG_FATFS_LFN_STACK", "CONFIG_FATFS_LFN_HEAP", "CONFIG_FATFS_MAX_LFN",
            "CONFIG_FATFS_API_ENCODING_ANSI_OEM", "CONFIG_FATFS_API_ENCODING_UTF_8", "CONFIG_FATFS_VOLUME_COUNT",
            "CONFIG_WL_SECTOR_SIZE_4096", "CONFIG_WL_SECTOR_SIZE_512", "CONFIG_WL_SECTOR_SIZE ")
    lines = [l for l in text.splitlines() if not any(l.startswith(f"#define {d}") for d in drop)]
    lines += [
        "/* blink_controller: the FatFs options of technical approach 3.11 (riscv_compile_check.py) */",
        "#define CONFIG_FATFS_LFN_HEAP 1",
        "#define CONFIG_FATFS_MAX_LFN 255",
        "#define CONFIG_FATFS_API_ENCODING_UTF_8 1",
        "#define CONFIG_FATFS_VOLUME_COUNT 3",
        "#define CONFIG_WL_SECTOR_SIZE_512 1",
        "#define CONFIG_WL_SECTOR_SIZE 512",
    ]
    dst_dir.mkdir(parents=True, exist_ok=True)
    (dst_dir / "sdkconfig.h").write_text("\n".join(lines) + "\n", encoding="utf-8")


def split_command(command: str) -> tuple[str, list[str]]:
    """(compiler, flags) of a compile_commands entry, without its -o and -c."""
    head, rest = command.split(" ", 1)
    rest = re.split(r" -o \S+ -c \S+\s*$", rest)[0]
    return head, shlex.split(rest)


def part2(gcc: Path, build: Path, out: Path) -> bool:
    entries = json.loads((build / "compile_commands.json").read_text(encoding="utf-8"))
    idf_fatfs = None
    fatfs_entries = []
    for e in entries:
        f = e["file"].replace("\\", "/")
        m = re.search(r"^(.*/components/fatfs)/(.+)$", f)
        if m:
            idf_fatfs = m.group(1)
            fatfs_entries.append((m.group(2), e))
    if not fatfs_entries:
        print("  no fatfs sources in that build")
        return False
    config_dir = (build / "config").as_posix()
    cfg_out = out / "idf_config"
    patched_sdkconfig(build / "config" / "sdkconfig.h", cfg_out)
    ours = FATFS.as_posix()

    def retarget(flags: list[str]) -> list[str]:
        # Windows paths: compare without case (the build may spell the drive "U:", we "u:").
        res = []
        for f in flags:
            if f.startswith("-I"):
                p = f[2:].replace("\\", "/")
                if p.lower() == config_dir.lower():
                    f = "-I" + cfg_out.as_posix()
                elif p.lower().startswith(idf_fatfs.lower() + "/"):
                    f = "-I" + ours + p[len(idf_fatfs):]
            res.append(f)
        return res

    ok_all = True
    objdir = out / "idf_objs"
    objdir.mkdir(parents=True, exist_ok=True)
    ffc_flags = None
    for rel, e in fatfs_entries:
        _, flags = split_command(e["command"])
        flags = retarget(flags)
        if rel == "src/ff.c":
            ffc_flags = flags
        src = FATFS / rel
        obj = objdir / ("fatfs_" + rel.replace("/", "_") + ".o")
        ok, msg = run([str(gcc), *flags, "-c", str(src), "-o", str(obj)])
        ok_all &= ok
        warn = msg.count("warning:")
        print(f"  [{'ok' if ok else 'FAIL'}] fatfs/{rel} (IDF flags){f', {warn} warning(s)' if warn else ''}" +
              (f"\n{msg}" if not ok or warn else ""))
    if ffc_flags is None:
        return False
    for cw in (0, 1):
        for src in core_sources():
            obj = objdir / f"core_cw{cw}_{src.stem}.o"
            cmd = [str(gcc), *ffc_flags, f"-I{CORE / 'include'}", f"-I{CORE / 'port' / 'esp_idf'}",
                   f"-DBC_CARD_WRITE={cw}", "-Wextra", "-Werror", "-Wno-error=unused-parameter",
                   "-c", str(src), "-o", str(obj)]
            ok, msg = run(cmd)
            ok_all &= ok and "warning:" not in msg
            print(f"  [{'ok' if ok and 'warning:' not in msg else 'FAIL'}] blink_core BC_CARD_WRITE={cw} {src.name} (IDF flags)"
                  + (f"\n{msg}" if msg else ""))
    return ok_all


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--gcc", type=Path, default=DEFAULT_GCC)
    ap.add_argument("--idf-build", type=Path, default=None)
    args = ap.parse_args()
    if not args.gcc.is_file():
        sys.exit(f"compiler not found: {args.gcc}")
    ok, ver = run([str(args.gcc), "--version"])
    print(ver.splitlines()[0])
    print("part 1: blink_core, -std=gnu11 -Wall -Wextra -Werror")
    good = part1(args.gcc, args.out)
    if args.idf_build is not None:
        print(f"part 2: ESP-IDF compile commands of {args.idf_build}")
        good &= part2(args.gcc, args.idf_build, args.out)
    print("OK" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
