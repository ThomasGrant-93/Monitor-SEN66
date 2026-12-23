idf_component_register(
        SRCS
        "app_main.c"
        "air.c"
        "display.c"
        "ha_mqtt.c"
        "history.c"
        "i18n.c"
        "mic.c"
        "fonts/fonts.c"
        "fonts/font_de_14.c"
        "fonts/font_de_16.c"
        "fonts/font_de_22.c"
        "fonts/font_de_28.c"
        "fonts/font_de_48.c"
        "fonts/font_ru_14.c"
        "fonts/font_ru_16.c"
        "fonts/font_ru_22.c"
        "fonts/font_ru_28.c"
        "fonts/font_ru_48.c"
        "net.c"
        "pmu_axp2101.c"
        "sound.c"
        "rtc_pcf85063.c"
        "sen66.c"
        "settings.c"
        "ui.c"
        "webcfg.c"
        INCLUDE_DIRS
        "."
        PRIV_REQUIRES
        driver
        esp_driver_i2s
        esp_lcd
        esp_timer
        esp_wifi
        esp_netif
        esp_http_server
        esp_app_format
        app_update
        mqtt
        cjson
        nvs_flash
)

# LVGL generates/expects the standard conditional include; on ESP-IDF the header is
# plain "lvgl.h".
target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_LVGL_H_INCLUDE_SIMPLE)
