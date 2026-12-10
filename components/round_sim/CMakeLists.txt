idf_component_register(
    SRCS "round_sim.c"
    INCLUDE_DIRS "include"
    REQUIRES board_es3c28p lvgl esp_timer esp_psram esp_driver_gpio
)
