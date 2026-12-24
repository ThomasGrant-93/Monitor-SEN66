# Desktop simulator (SDL2): builds the SAME UI and the same logic as
# the firmware, with synthetic data. Iterating here is 10x faster than
# flashing.
#
#   cmake -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build -j
#   ./build/sen66_sim
cmake_minimum_required(VERSION 3.16)
project(sen66_sim C)

set(CMAKE_C_STANDARD 11)

set(REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(LVGL_DIR ${REPO_ROOT}/managed_components/lvgl__lvgl)

if (NOT EXISTS ${LVGL_DIR}/CMakeLists.txt)
    message(FATAL_ERROR
            "${LVGL_DIR} does not exist.\n"
            "Build the firmware once first (idf.py build) so the component "
            "manager downloads LVGL.")
endif ()

set(LV_CONF_PATH ${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h CACHE STRING "" FORCE)
set(LV_CONF_BUILD_DISABLE_EXAMPLES ON)
set(LV_CONF_BUILD_DISABLE_DEMOS ON)

add_subdirectory(${LVGL_DIR} lvgl)

find_package(SDL2 REQUIRED)
target_include_directories(lvgl PUBLIC ${SDL2_INCLUDE_DIRS})
target_link_libraries(lvgl PUBLIC SDL2::SDL2)

add_executable(sen66_sim
        main.c
        ${REPO_ROOT}/main/air.c
        ${REPO_ROOT}/main/boot_policy.c
        ${REPO_ROOT}/main/cfg_compat.c
        ${REPO_ROOT}/main/diag_events.c
        ${REPO_ROOT}/main/diag_report.c
        ${REPO_ROOT}/main/fw_meta.c
        ${REPO_ROOT}/main/history.c
        ${REPO_ROOT}/main/oled_care.c
        ${REPO_ROOT}/main/ota_state.c
        ${REPO_ROOT}/main/ui.c
        ${REPO_ROOT}/main/i18n.c
        ${REPO_ROOT}/main/fonts/fonts.c
        ${REPO_ROOT}/main/fonts/font_de_14.c
        ${REPO_ROOT}/main/fonts/font_de_16.c
        ${REPO_ROOT}/main/fonts/font_de_22.c
        ${REPO_ROOT}/main/fonts/font_de_28.c
        ${REPO_ROOT}/main/fonts/font_de_48.c
        ${REPO_ROOT}/main/fonts/font_ru_14.c
        ${REPO_ROOT}/main/fonts/font_ru_16.c
        ${REPO_ROOT}/main/fonts/font_ru_22.c
        ${REPO_ROOT}/main/fonts/font_ru_28.c
        ${REPO_ROOT}/main/fonts/font_ru_48.c
)
target_include_directories(sen66_sim PRIVATE ${REPO_ROOT}/main)
target_link_libraries(sen66_sim lvgl m)
