cmake_minimum_required(VERSION 3.16)

# ----------------------------------------------------------------------------
# Firmware identity
#
# main/version.h is the single source of the version string. It is read here so
# PROJECT_VER (which the build stamps into the image's application descriptor)
# is the same value the firmware logs and the web API reports. Without this, the
# descriptor carries the git describe string and disagrees with everything else.
# ----------------------------------------------------------------------------
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/main/version.h" _app_version_line
     REGEX "^#define[ \t]+APP_VERSION[ \t]+\"")
string(REGEX REPLACE "^.*\"([^\"]*)\".*$" "\\1" APP_VERSION_TEXT
       "${_app_version_line}")

if(APP_VERSION_TEXT STREQUAL "")
    message(FATAL_ERROR "Unable to read APP_VERSION from main/version.h")
endif()

# Not a cache variable on purpose: re-configuring after a version bump must pick
# the new value up, and a cached one would keep the old string forever.
set(PROJECT_VER "${APP_VERSION_TEXT}")

# Source revision, for the boot log, the web API and the release manifest. Git
# may legitimately be absent (a source tarball, a build sandbox): the fallback
# is the documented string and the build never fails over it.
set(FW_GIT_REV "unknown")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
        OUTPUT_VARIABLE _git_rev
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} status --porcelain
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
        OUTPUT_VARIABLE _git_dirty
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT _git_rev STREQUAL "")
        set(FW_GIT_REV "${_git_rev}")
        if(NOT _git_dirty STREQUAL "")
            set(FW_GIT_REV "${_git_rev}-dirty")
        endif()
    endif()
endif()

message(STATUS "Firmware ${APP_VERSION_TEXT} (${FW_GIT_REV})")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(monitor_sen66)
