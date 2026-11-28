idf_component_register(
    SRCS
        "app_main.c"
        "boot_seq.c"
        "settings.c"
        "evlog.c"
        "ui_watch.c"
        "clock_sync.c"
        "diag.c"
        "console_io.c"
        "console_cmds.c"
        "sd_gate.c"
        "sd_card.c"
        "usb_drive.c"
        "usb_host_port.c"
        "clip_scan.c"
        "clip_upload.c"
        "wifi_mgr.c"
        "hub_client.c"
        "hub_events.c"
        "media_jpeg.c"
        "stills.c"
        "alerts.c"
        "ui_alerts.c"
        "board_display.c"
        "ui.c"
        "ui_live.c"
        "live_session.c"
        "live_video.c"
        "live_audio.c"
        "ota.c"
        "fonts/app_fonts.c"
        "fonts/montserrat_ext_16.c"
        "fonts/montserrat_ext_20.c"
        "fonts/montserrat_ext_28.c"
    INCLUDE_DIRS "." "fonts")

# Link-time interception of four esp_tinyusb MSC callbacks (usb_drive.c, "link-time wrappers"),
# as in spike S1. TinyUSB's calls go to __wrap_<name> here, which forwards to esp_tinyusb's own
# implementation (__real_<name>) unless the "medium not present" test hook is active. The
# esp_tinyusb component itself stays unmodified.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=tud_msc_test_unit_ready_cb"
    "-Wl,--wrap=tud_msc_capacity_cb"
    "-Wl,--wrap=tud_msc_read10_cb"
    "-Wl,--wrap=tud_msc_write10_cb")

# The project-wide -Wno-format (for components shared with bedside_clock) must not hide a wrong
# printf argument in this firmware's own files; -Wextra as blink_core uses it.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wformat -Wextra -Wno-unused-parameter)
# Generated font tables: not our code to lint.
set_source_files_properties(
    "fonts/montserrat_ext_16.c" "fonts/montserrat_ext_20.c" "fonts/montserrat_ext_28.c"
    PROPERTIES COMPILE_OPTIONS "-Wno-extra")
