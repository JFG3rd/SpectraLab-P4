idf_component_register(
    SRCS
        "src/qr_scan.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        esp_common
        esp_system
        esp_timer
        esp_video
        quirc
        freertos
        esp32_p4_function_ev_board   # bsp_i2c_get_handle(): SCCB shares the board bus
)
