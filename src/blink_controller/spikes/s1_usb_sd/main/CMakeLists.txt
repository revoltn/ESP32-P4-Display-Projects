idf_component_register(
    SRCS
        "main.c"
        "cmds.c"
        "console_io.c"
        "diag.c"
        "evt.c"
        "net_test.c"
        "sd_card.c"
        "sd_test.c"
        "sd_trace.c"
        "usb_drive.c"
        "wifi_link.c"
    INCLUDE_DIRS ".")

# Link-time interception of four esp_tinyusb MSC callbacks (usb_drive.c, "link-time
# wrappers"). TinyUSB's calls go to __wrap_<name> in this component, which forwards to
# esp_tinyusb's own implementation (__real_<name>) unless the "usb medium" test hook is
# active. The esp_tinyusb component itself stays unmodified.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=tud_msc_test_unit_ready_cb"
    "-Wl,--wrap=tud_msc_capacity_cb"
    "-Wl,--wrap=tud_msc_read10_cb"
    "-Wl,--wrap=tud_msc_write10_cb")
