# blink_core source lists, shared by the ESP-IDF component build (CMakeLists.txt
# next to this file) and the PC test build (firmware/test_host).

set(BLINK_CORE_DIR ${CMAKE_CURRENT_LIST_DIR})

# Plain C11: no FatFs, no ESP-IDF, no operating system.
set(BLINK_CORE_PURE_SRCS
    ${BLINK_CORE_DIR}/src/bc_types.c
    ${BLINK_CORE_DIR}/src/bc_crc32.c
    ${BLINK_CORE_DIR}/src/bc_json.c
    ${BLINK_CORE_DIR}/src/bc_blkdev.c
    ${BLINK_CORE_DIR}/src/bc_sm2path.c
    ${BLINK_CORE_DIR}/src/bc_mp4.c
    ${BLINK_CORE_DIR}/src/bc_journal.c
    ${BLINK_CORE_DIR}/src/bc_gate.c
    ${BLINK_CORE_DIR}/src/bc_drive.c
    ${BLINK_CORE_DIR}/src/bc_clips.c
    ${BLINK_CORE_DIR}/src/bc_scan.c
    ${BLINK_CORE_DIR}/src/bc_upload.c
    ${BLINK_CORE_DIR}/src/bc_hubmsg.c
    ${BLINK_CORE_DIR}/src/bc_alert.c
    ${BLINK_CORE_DIR}/src/bc_chime.c
    ${BLINK_CORE_DIR}/src/bc_live.c
    ${BLINK_CORE_DIR}/src/bc_hublink.c
    ${BLINK_CORE_DIR}/src/bc_boot.c
)

# Needs FatFs's ff.h and diskio.h (and whatever that build's ffconf.h includes).
set(BLINK_CORE_FATFS_SRCS
    ${BLINK_CORE_DIR}/src/bc_fatfs.c
)

# Needs the ESP-IDF fatfs component's diskio_impl.h.
set(BLINK_CORE_IDF_SRCS
    ${BLINK_CORE_DIR}/port/esp_idf/bc_fatfs_idf.c
)

set(BLINK_CORE_INCLUDE_DIR ${BLINK_CORE_DIR}/include)
set(BLINK_CORE_IDF_INCLUDE_DIR ${BLINK_CORE_DIR}/port/esp_idf)
