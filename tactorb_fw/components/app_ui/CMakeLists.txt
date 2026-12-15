idf_component_register(
    SRCS "src/app_ui.c" "src/app_ui_aura.c" "src/app_ui_focus.c" "src/tactorb_focus_masks.c" "src/tactorb_launcher_masks.c" "src/tactorb_num88.c" "src/app_ui_wallet.c" "src/tactorb_cn24.c" "src/tactorb_cn20.c" "src/tactorb_cn32.c" "src/app_ui_theme.c" "src/app_ui_pages.c" "src/lv_font_montserrat_124.c" "src/lv_font_montserrat_132.c" "src/lv_font_montserrat_116.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp_143c lvgl hw_diag_ui nvs_flash esp_timer
)
