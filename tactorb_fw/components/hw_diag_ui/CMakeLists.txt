idf_component_register(
    SRCS "src/hw_diag_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp_143c lvgl esp_wifi esp_netif esp_event nvs_flash esp_timer
)
