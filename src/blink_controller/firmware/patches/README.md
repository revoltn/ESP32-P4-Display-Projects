# Local patches

## `components/fatfs`: ESP-IDF's FatFs with exFAT enabled

**Source.** ESP-IDF v5.5.5 (`git describe` = `v5.5.5`, commit `b774170ff4`),
`components/fatfs/`, which carries FatFs R0.15 (`FFCONF_DEF 80286`) by ChaN plus Espressif's
glue. Copied on 2026-11-21.

**Why.** The Blink Sync Module 2 formats its drive as MBR + exFAT. IDF 5.5 hardcodes
`FF_FS_EXFAT 0` and has no Kconfig option for it (research findings section 9). Without exFAT the
clip scan cannot read the card, and esp_tinyusb's application-mount path would see "no
filesystem" on that card, which is the condition under which it formats (the format trap,
research findings section 8). A project component named `fatfs` overrides IDF's own; confirm
in the first firmware build log that `components/fatfs` is the one used.

**What was copied.** `CMakeLists.txt`, `Kconfig`, `project_include.cmake`, `sbom.yml`,
`diskio/`, `port/`, `src/`, `vfs/`. Not copied: `fatfs_utils/`, `fatfsgen.py`, `fatfsparse.py`,
`wl_fatfsgen.py`, `host_test/`, `test_apps/`, `test_fatfsgen/` (host tools and IDF's own tests;
`project_include.cmake` already refers to the generators under `${idf_path}`, so image
generation still works). Line endings are LF (the IDF checkout on this PC has CRLF).

**What changed.** Only `src/ffconf.h`. Every changed line ends in `/* LOCAL PATCH */`, and each
change has a comment saying why (14 marked lines):

| Option | IDF value | Here | Why |
|---|---|---|---|
| `FF_FS_EXFAT` | `0` | `1` | the purpose of the copy |
| `FF_USE_LABEL` | `CONFIG_FATFS_USE_LABEL` | `1` if that option is set, else `0` | ff.c uses `FF_USE_LABEL` in a C expression inside its exFAT-only code (`dir_read`, line 2332). A real `sdkconfig.h` does not define a bool option that is off (the default here), so with exFAT on the unpatched line stops the build with "`CONFIG_FATFS_USE_LABEL` undeclared". IDF never compiled that code because it ships with exFAT off. Same meaning, always defined. |
| `FF_FS_READONLY` | `0` | `0`, inside `#ifndef` | lets the PC test build pass `-DFF_FS_READONLY=1` for a second FatFs with no writing function (proves at link time that the scan needs none). Firmware builds never define it. |
| `FF_USE_MKFS` | `1` | `1`, inside `#ifndef` | same reason; the read-only PC build sets `0` |

Check it yourself (PowerShell or Git Bash):

```
diff -r --strip-trailing-cr C:/Users/kent/esp/esp-idf/components/fatfs src/blink_controller/firmware/components/fatfs
```

prints only `src/ffconf.h` and the folders listed above as not copied.

**Settings the firmware needs** (`sdkconfig.defaults`; `bc_fatfs.c` stops the build with an
`#error` if the first two are missing):

```
CONFIG_FATFS_LFN_HEAP=y
CONFIG_FATFS_MAX_LFN=255
CONFIG_FATFS_API_ENCODING_UTF_8=y
CONFIG_FATFS_VOLUME_COUNT=3      # esp_tinyusb's storage + blink_core's scan + its clip reader
CONFIG_WL_SECTOR_SIZE_512=y
```

**Verified** (2026-11-21, `firmware/test_host/scripts/riscv_compile_check.py --idf-build
src/bedside_clock/build_jc8012p4a1c_mww`): the compile commands ESP-IDF 5.5.5 generated for the
10.1" board were replayed for all ten sources of this copy (`ff.c`, `ffunicode.c`, `ffsystem.c`,
the four `diskio_*.c`, the three `vfs_fat*.c`) with that build's `sdkconfig.h` plus the settings
above: all compile, no warning. The PC tests run the same `ff.c` with exFAT and FAT32 volumes.
No firmware image has been linked with it yet.

**Licences.** FatFs: ChaN's BSD-style one-clause licence (header of `src/ff.c`, kept). Espressif's
files: Apache-2.0 (their headers, kept). exFAT: Microsoft published the specification in 2019;
whether enabling it needs any further step for binaries that are published is a question for
`docs/licensing.md` before release (technical approach section 10 already says so).

**Updating ESP-IDF.** Copy the new `components/fatfs` over this folder (same file list), then
re-apply the four `ffconf.h` changes above, keep the `LOCAL PATCH` markers, and rerun
`riscv_compile_check.py` and the PC tests. If a newer IDF makes exFAT a Kconfig option, delete
this copy instead.
