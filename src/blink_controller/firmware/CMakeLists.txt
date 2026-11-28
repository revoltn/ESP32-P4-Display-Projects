# blink_controller display firmware (milestones M1: clip pump and summary screen; M3: live view) for the
# Guition JC8012P4A1C 10.1" (ESP32-P4 rev v1.3 + ESP32-C6). Design: docs/technical_approach_v01.md
# section 3. Build: see firmware/README.md.
cmake_minimum_required(VERSION 3.16)
# Windows long-path guard (same as src/bedside_clock and the spikes)
set(CMAKE_OBJECT_PATH_MAX 512)
# Version reported to the hub (POST /device/register) and shown on the diagnostics page.
set(PROJECT_VER "0.3.2-db-dev")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Components shared with bedside_clock print with %d/%u on uint32_t; main/ turns -Wformat back on.
add_compile_options(-Wno-format)
project(blink_controller)
