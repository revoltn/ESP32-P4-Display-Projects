# PC test bed for blink_core.
# SPDX-License-Identifier: MIT
#
#   cmake -S firmware/test_host -B firmware/test_host/build -G Ninja
#   cmake --build firmware/test_host/build
#   ctest --test-dir firmware/test_host/build --output-on-failure
#
# Two FatFs builds are made from the project's fatfs component (the exFAT-enabled copy):
#
#   fatfs_ro  FF_FS_READONLY=1, FF_USE_MKFS=0. f_write, f_mkfs, f_unlink and friends do not exist
#             in it. bc_scan (the CLI that scans a disk image) links against this one, so the build
#             itself proves that the clip scan and the clip reader need no writing function.
#   fatfs_rw  the component's own settings. Only the test bed's Sync Module stand-in (sm2sim.c)
#             and the image builder use its writing functions; blink_core does not call them.
#
# blink_core is built twice: BC_CARD_WRITE=0 (the read-only firmware build) and BC_CARD_WRITE=1
# (with the cleanup pieces), and the unit tests that depend on the difference run against both.

cmake_minimum_required(VERSION 3.16)
project(blink_core_test_host C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

get_filename_component(FW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(FATFS_DIR ${FW_DIR}/components/fatfs)
include(${FW_DIR}/components/blink_core/sources.cmake)

if(MSVC)
    set(BC_STRICT /W4 /WX)
    set(BC_THIRD_PARTY_WARN /W1)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    # FatFs must see what the ESP32 compiler sees, not its _WIN32 branch (see the file).
    add_compile_options(/FI${CMAKE_CURRENT_SOURCE_DIR}/shim_msvc/msvc_prelude.h)
else()
    set(BC_STRICT -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes)
    set(BC_THIRD_PARTY_WARN -w)
endif()

# ---- FatFs (third party: the component's sources, compiled unchanged) ------------------------

set(FATFS_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/shim        # sdkconfig.h, esp_err.h, freertos/*.h stand-ins
    ${FATFS_DIR}/src                        # ff.h, ffconf.h, diskio.h
    ${FATFS_DIR}/diskio                     # diskio_impl.h
    ${CMAKE_CURRENT_SOURCE_DIR}/port)
if(MSVC)
    list(APPEND FATFS_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/shim_msvc)   # sys/param.h
endif()

function(add_fatfs name readonly)
    add_library(${name} STATIC
        ${FATFS_DIR}/src/ff.c
        ${FATFS_DIR}/src/ffunicode.c
        ${CMAKE_CURRENT_SOURCE_DIR}/port/ff_port_host.c)
    target_include_directories(${name} PUBLIC ${FATFS_INCLUDES})
    if(readonly)
        target_compile_definitions(${name} PUBLIC FF_FS_READONLY=1 FF_USE_MKFS=0)
    endif()
    target_compile_options(${name} PRIVATE ${BC_THIRD_PARTY_WARN})
endfunction()

add_fatfs(fatfs_ro ON)
add_fatfs(fatfs_rw OFF)

# ---- blink_core ------------------------------------------------------------------------------

function(add_blink_core name card_write fatfs)
    add_library(${name} STATIC ${BLINK_CORE_PURE_SRCS} ${BLINK_CORE_FATFS_SRCS} ${BLINK_CORE_IDF_SRCS})
    target_include_directories(${name} PUBLIC ${BLINK_CORE_INCLUDE_DIR} ${BLINK_CORE_IDF_INCLUDE_DIR})
    target_compile_definitions(${name} PUBLIC BC_CARD_WRITE=${card_write})
    target_compile_options(${name} PRIVATE ${BC_STRICT})
    target_link_libraries(${name} PUBLIC ${fatfs})
endfunction()

add_blink_core(blink_core_ro 0 fatfs_ro)      # what the firmware ships, against read-only FatFs
add_blink_core(blink_core_rw_ff 0 fatfs_rw)   # the same code, beside the SM2 stand-in's FatFs
add_blink_core(blink_core_cw 1 fatfs_rw)      # BC_CARD_WRITE=1

# ---- the test bed: simulated card, SM2 stand-in, MP4 generator, hub stand-in ----------------

add_library(testbed STATIC
    sim/simdisk.c
    sim/sm2sim.c
    sim/mp4gen.c
    sim/hubsim.c
    sim/imgfile.c)
target_include_directories(testbed PUBLIC sim)
target_compile_options(testbed PRIVATE ${BC_STRICT})
target_link_libraries(testbed PUBLIC blink_core_rw_ff)

# ---- unit and scenario tests -----------------------------------------------------------------

set(UNIT_TESTS
    tests/bctest_main.c
    tests/test_basics.c
    tests/test_rules.c
    tests/test_journal_gate.c
    tests/test_drive.c
    tests/test_hubmsg.c
    tests/test_live.c
    tests/test_alert.c)

add_executable(bc_tests
    ${UNIT_TESTS}
    tests/test_hubproto.c
    tests/rig.c
    tests/test_scan.c
    tests/test_reader.c
    tests/test_e2e.c
    tests/suites_main.c)
target_include_directories(bc_tests PRIVATE tests)
target_compile_options(bc_tests PRIVATE ${BC_STRICT})
target_link_libraries(bc_tests PRIVATE testbed)

add_executable(bc_tests_cw
    ${UNIT_TESTS}
    tests/test_hubproto.c
    sim/mp4gen.c
    tests/suites_cw.c)
target_include_directories(bc_tests_cw PRIVATE tests sim)
target_compile_options(bc_tests_cw PRIVATE ${BC_STRICT})
target_link_libraries(bc_tests_cw PRIVATE blink_core_cw)

# ---- tools -----------------------------------------------------------------------------------

# Disk-image builder: MBR + exFAT (or FAT32) with the SM2 skeleton and clips. Uses f_mkfs and the
# writing functions of fatfs_rw. Host tool only; nothing like it exists in firmware.
add_executable(bc_mkimage tools/bc_mkimage.c)
target_compile_options(bc_mkimage PRIVATE ${BC_STRICT})
target_link_libraries(bc_mkimage PRIVATE testbed)

# Scan any raw image and print what would be uploaded. Linked against fatfs_ro.
add_executable(bc_scan tools/bc_scan.c sim/imgfile.c)
target_include_directories(bc_scan PRIVATE sim)
target_compile_options(bc_scan PRIVATE ${BC_STRICT})
target_link_libraries(bc_scan PRIVATE blink_core_ro)

# ---- ctest -----------------------------------------------------------------------------------

enable_testing()
add_test(NAME unit_and_scenarios COMMAND bc_tests)
add_test(NAME unit_card_write_build COMMAND bc_tests_cw)

# Image round trip: build an image with the image builder, scan it with the read-only CLI.
set(IMG ${CMAKE_CURRENT_BINARY_DIR}/demo_exfat.img)
add_test(NAME image_build COMMAND bc_mkimage ${IMG} --demo)
add_test(NAME image_scan COMMAND bc_scan ${IMG} --expect-ready 6 --expect-quarantined 0)
set_tests_properties(image_scan PROPERTIES DEPENDS image_build)
set(IMG32 ${CMAKE_CURRENT_BINARY_DIR}/demo_fat32.img)
add_test(NAME image_build_fat32 COMMAND bc_mkimage ${IMG32} --demo --fs fat32 --part-start 62)
add_test(NAME image_scan_fat32 COMMAND bc_scan ${IMG32} --expect-ready 6)
set_tests_properties(image_scan_fat32 PROPERTIES DEPENDS image_build_fat32)
