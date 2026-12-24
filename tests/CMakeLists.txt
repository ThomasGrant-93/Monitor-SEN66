# Host tests for the pure logic modules. No ESP-IDF, no LVGL, no board:
#   cmake -B build -S tests && cmake --build build -j && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(sen66_tests C)

set(CMAKE_C_STANDARD 11)

set(REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

enable_testing()

add_executable(test_oled_care
        test_oled_care.c
        ${REPO_ROOT}/main/oled_care.c
)
target_include_directories(test_oled_care PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_oled_care PRIVATE -Wall -Wextra)

add_test(NAME oled_care COMMAND test_oled_care)

# Firmware identity and image validation: the version, the header and the
# acceptance policy that decide whether an uploaded file is even considered.
add_executable(test_fw_meta
        test_fw_meta.c
        ${REPO_ROOT}/main/fw_meta.c
)
target_include_directories(test_fw_meta PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_fw_meta PRIVATE -Wall -Wextra)

add_test(NAME fw_meta COMMAND test_fw_meta)

# The OTA state machine: one session at a time, no reboot before verification.
add_executable(test_ota_state
        test_ota_state.c
        ${REPO_ROOT}/main/ota_state.c
)
target_include_directories(test_ota_state PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_ota_state PRIVATE -Wall -Wextra)

add_test(NAME ota_state COMMAND test_ota_state)

# Boot validation: what is checked before a new image is kept, and what may
# never be a reason to throw a working image away.
add_executable(test_boot_policy
        test_boot_policy.c
        ${REPO_ROOT}/main/boot_policy.c
)
target_include_directories(test_boot_policy PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_boot_policy PRIVATE -Wall -Wextra)

add_test(NAME boot_policy COMMAND test_boot_policy)

# Configuration compatibility: which saved settings blob may be loaded, and the
# promise that one that cannot be read is never deleted.
add_executable(test_cfg_compat
        test_cfg_compat.c
        ${REPO_ROOT}/main/cfg_compat.c
)
target_include_directories(test_cfg_compat PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_cfg_compat PRIVATE -Wall -Wextra)

add_test(NAME cfg_compat COMMAND test_cfg_compat)

# Diagnostics: the pure snapshot formatters and the bounded event ring. The
# platform collector (diag.c) is not here: it needs the board.
add_executable(test_diag
        test_diag.c
        ${REPO_ROOT}/main/diag_events.c
        ${REPO_ROOT}/main/diag_report.c
)
target_include_directories(test_diag PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_diag PRIVATE -Wall -Wextra)

add_test(NAME diag COMMAND test_diag)

# Air quality classification and the history window: the two pure behaviours the
# Overview and History pages depend on. `air` is the overall level and its
# driver (which must ignore a missing CO2); `history` is the window state word
# (a series with data is never "no data").
add_executable(test_air
        test_air.c
        ${REPO_ROOT}/main/air.c
        ${REPO_ROOT}/main/history.c
)
target_include_directories(test_air PRIVATE ${REPO_ROOT}/main)
target_compile_options(test_air PRIVATE -Wall -Wextra)

# history.c scales its samples with lrintf.
target_link_libraries(test_air PRIVATE m)

add_test(NAME air COMMAND test_air)
