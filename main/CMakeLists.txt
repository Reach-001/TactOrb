idf_component_register(
    SRCS "main.c" "ui_round_demo.c"
    INCLUDE_DIRS "."
    REQUIRES round_sim board_es3c28p lvgl esp_timer
)
