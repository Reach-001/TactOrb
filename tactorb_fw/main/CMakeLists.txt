idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES bsp_143c hw_diag_ui app_ui lvgl nvs_flash esp_psram
)
