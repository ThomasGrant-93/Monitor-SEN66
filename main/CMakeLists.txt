idf_component_register(
        SRCS
        "app_main.c"
        "air.c"
        "boot_policy.c"
        "cfg_compat.c"
        "diag.c"
        "diag_events.c"
        "diag_report.c"
        "display.c"
        "fw_auth.c"
        "fw_boot.c"
        "fw_diag.c"
        "fw_meta.c"
        "fw_ota.c"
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
        "oled_care.c"
        "ota_state.c"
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
        spi_flash
        mqtt
        cjson
        nvs_flash
)

# LVGL generates/expects the standard conditional include; on ESP-IDF the header is
# plain "lvgl.h".
target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_LVGL_H_INCLUDE_SIMPLE)

# Firmware identity that cannot be derived from version.h alone.
#
# FW_GIT_REV comes from the top-level CMakeLists (git, or "unknown" when git is
# not available). FW_BUILD_TYPE follows the compiler optimisation profile: IDF
# has no single release switch and its builds do not define NDEBUG, so a
# non-debug optimisation is what "release" means here.
if(NOT DEFINED FW_GIT_REV)
    set(FW_GIT_REV "unknown")
endif()

if(CONFIG_COMPILER_OPTIMIZATION_DEBUG)
    set(FW_BUILD_TYPE "debug")
else()
    set(FW_BUILD_TYPE "release")
endif()

target_compile_definitions(${COMPONENT_LIB} PRIVATE
        FW_GIT_REV="${FW_GIT_REV}"
        FW_BUILD_TYPE="${FW_BUILD_TYPE}")
