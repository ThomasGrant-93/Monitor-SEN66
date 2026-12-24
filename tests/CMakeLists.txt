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
