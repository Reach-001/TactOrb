idf_component_register(
    SRCS "lcd_ili9341v.c" "touch_ft6336g.c" "battery_adc.c" "audio_amp.c" "haptic_lra.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_spi esp_driver_gpio esp_driver_ledc esp_driver_i2c esp_driver_i2s esp_adc
)
