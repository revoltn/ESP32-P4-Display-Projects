idf_component_register(
    SRCS
        app_main.c
        board_display.c
        console.c
        net_wifi.c
        settings.c
        stats.c
        stream_client.c
        ui_strip.c
        video_sink.c
    INCLUDE_DIRS .
    # One 800x1120 baseline 4:2:0 frame of the sender's test card (send_mjpeg.py
    # --dump-frame), for the "card" console command: decoder and panel without a network.
    EMBED_FILES test_card_800x1120.jpg)

# The project-wide -Wno-format (needed by components shared with bedside_clock) must not
# hide a wrong printf argument in the spike's own files: uint32_t is "unsigned long" here.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wformat)
