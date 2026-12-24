// Firmware identity and image validation.
//
// This module is PURE: it includes nothing from ESP-IDF and nothing from LVGL,
// so the host tests and the desktop simulator compile it unchanged, exactly
// like oled_care.c. The IDF glue (fw_boot.c, fw_ota.c) calls into it and adds
// the flash and OTA APIs.
//
// Two jobs live here:
//
//   1. Identity. One place that knows the product name, the version string,
//      the target, the configuration schema this firmware understands and the
//      build revision, so the boot log, /api/firmware and the release manifest
//      cannot disagree with each other.
//
//   2. Image validation. The ESP application image is parsed field by field
//      from bytes, which is what makes "wrong target", "invalid image" and
//      "oversized image" rejections testable without a board. The appended
//      SHA-256 is only checked by esp_ota_end(); what is verified here is the
//      structure and the metadata.
//
// What this module does NOT do: authenticate the publisher. Secure Boot is not
// enabled in this project, so an accepted image is integrity-checked and
// metadata-checked, not signature-checked. See README ("Firmware lifecycle").
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The version string is defined once, in version.h, and reaches the image
// descriptor through PROJECT_VER (set from the same file by the top-level
// CMakeLists). FW_VERSION is the only name the code uses, so the boot log, the
// web API, the release manifest and the image itself cannot disagree.
#include "version.h"

#define FW_VERSION APP_VERSION

/* -------------------------------------------------------------- identity */

// The product, as published (README title, MakerWorld listing).
#define FW_PRODUCT_NAME "AirRing"

// The device name used by MQTT, the web page title and NVS defaults. It is the
// name users see in Home Assistant; it is deliberately NOT the product name,
// and changing it would rename existing Home Assistant devices.
#define FW_DEVICE_NAME "Monitor SEN66"

// CMake project name, i.e. what appears in the image's app descriptor. The
// update path compares the candidate against the running firmware, so a fork
// that renames the project keeps working: both sides change together.
#define FW_PROJECT_NAME "monitor_sen66"

// Configuration schema this firmware reads and writes. It must equal
// CFG_VERSION in settings.c: the two are checked against each other by
// settings_load() and by the OTA compatibility check.
#define FW_CONFIG_SCHEMA 1U

// Target chip. FW_TARGET_CHIP_ID is the numeric id in the ESP image header
// (0x0009 = ESP32-S3); fw_ota.c asserts at compile time that it still matches
// the configured IDF target.
#define FW_TARGET_NAME   "esp32s3"
#define FW_TARGET_CHIP_ID 0x0009U

// Source revision, injected by CMake from Git. "unknown" when Git is not
// available, which is the documented fallback: the build never fails over it.
#ifndef FW_GIT_REV
#define FW_GIT_REV "unknown"
#endif

// Build type. The firmware build defines FW_BUILD_TYPE from the compiler
// optimisation profile (see main/CMakeLists.txt), because IDF has no single
// release switch and its builds do not define NDEBUG. The fallback keeps host
// builds honest: without the definition, NDEBUG decides.
#ifndef FW_BUILD_TYPE
#ifdef NDEBUG
#define FW_BUILD_TYPE "release"
#else
#define FW_BUILD_TYPE "debug"
#endif
#endif

/* ---------------------------------------------------------------- version */

// A semantic version: MAJOR.MINOR.PATCH with an optional -prerelease. Build
// metadata (+...) is ignored. A string that is not a version (for instance an
// IDF-generated git revision like "8dd4974-dirty") parses as valid == false
// rather than as zero, so callers can tell "older" from "not a version".
#define FW_VERSION_TEXT_MAX 32

typedef struct {
    uint16_t major;
    uint16_t minor;
    uint16_t patch;
    char prerelease[16];
    bool valid;
} fw_version_t;

// Parse "1.7.3", "v1.7.3", "1.7.3-rc1", "1.7.3+build5". Returns false and
// leaves `out` zeroed (valid == false) when the text is not a version.
bool fw_version_parse(const char *text, fw_version_t *out);

// Standard ordering: -1, 0 or 1. A prerelease sorts BEFORE the release it
// belongs to (1.7.3-rc1 < 1.7.3). Invalid versions compare as equal (0) and
// callers must not treat that as "same version"; check `valid` first.
int fw_version_compare(const fw_version_t *a, const fw_version_t *b);

// Render a parsed version into `out`. Returns the number of characters that
// would have been written (like snprintf), so a truncation is detectable.
size_t fw_version_write(const fw_version_t *v, char *out, size_t len);

/* ----------------------------------------------------------------- image */

#define FW_IMAGE_HEADER_SIZE 24U
#define FW_APP_DESC_OFFSET   0x20U
#define FW_APP_DESC_SIZE     256U
#define FW_IMAGE_MAX_SEGMENTS 16U
#define FW_IMAGE_DESC_MAGIC  0xABCD5432U

// Bytes that must be readable before the header and the app descriptor can be
// parsed at all.
#define FW_IMAGE_MIN_HEAD_BYTES (FW_APP_DESC_OFFSET + FW_APP_DESC_SIZE)

typedef struct {
    char version[FW_VERSION_TEXT_MAX]; // descriptor: version string
    char project[32];                  // descriptor: project_name
    char idf_ver[32];                  // descriptor: IDF version
    char time[16];                     // descriptor: compile time
    char date[16];                     // descriptor: compile date
    uint8_t elf_sha256[32];            // descriptor: hash of the linked ELF
    uint32_t secure_version;           // descriptor: anti-rollback counter
    uint8_t spi_flash_mode;            // descriptor: for the OTA mode check
} fw_app_desc_t;

typedef struct {
    uint8_t segment_count;
    uint8_t spi_mode;
    uint8_t spi_speed;
    uint8_t spi_size;
    uint32_t entry_addr;
    uint16_t chip_id;
    uint16_t min_chip_rev_full;
    uint16_t max_chip_rev_full;
    bool hash_appended;
    bool has_desc;
    fw_app_desc_t desc;
} fw_image_t;

typedef enum {
    FW_IMAGE_OK = 0,

    // Structure
    FW_IMAGE_ERR_SHORT,       // fewer bytes than a header + descriptor
    FW_IMAGE_ERR_MAGIC,       // not an ESP image at all
    FW_IMAGE_ERR_SEGMENTS,    // segment count out of range
    FW_IMAGE_ERR_HEADER,      // header field out of range (SPI mode/size/hash)
    FW_IMAGE_ERR_DESC_MAGIC,  // app descriptor magic missing
    FW_IMAGE_ERR_DESC_TEXT,   // descriptor string not terminated
    FW_IMAGE_ERR_SEGMENT,     // a segment header is not plausible
    FW_IMAGE_ERR_SIZE,        // image body does not fit in the slot
    FW_IMAGE_ERR_READ,        // the read callback failed

    // Policy (checked by fw_image_accept)
    FW_IMAGE_ERR_CHIP,        // built for another chip
    FW_IMAGE_ERR_FLASH_MODE,  // different SPI flash mode than the running app
    FW_IMAGE_ERR_NO_HASH,     // no appended SHA-256: integrity cannot be checked
    FW_IMAGE_ERR_VERSION,     // descriptor carries no usable version
    FW_IMAGE_ERR_PROJECT,     // different product or project

    FW_IMAGE_ERR_COUNT
} fw_image_err_t;

// Stable machine-readable token ("wrong_target") for logs and JSON.
const char *fw_image_err_key(fw_image_err_t err);

// One human sentence, safe to show in the web panel.
const char *fw_image_err_text(fw_image_err_t err);

// Parse the image header and the app descriptor out of the first bytes of an
// image. Structural validation only: the target, project and version policy is
// fw_image_accept(). `head` must hold FW_IMAGE_MIN_HEAD_BYTES bytes.
fw_image_err_t fw_image_parse(const void *head, size_t len, fw_image_t *out);

typedef struct {
    bool check_chip;           // reject images for another chip
    bool check_flash_mode;     // reject a different SPI flash mode
    bool require_hash;         // reject images with no appended SHA-256
    bool require_version;      // reject images with no parseable version
    bool require_project;      // reject images with a different project name
    uint16_t expected_chip;
    uint8_t expected_flash_mode; // only when check_flash_mode
    char expected_project[32];  // only when require_project
} fw_accept_policy_t;

// The policy for a local OTA update: everything on. The IDF glue fills in the
// expected chip, flash mode and project from the running application, so a
// candidate is always compared against the firmware that is actually running.
fw_accept_policy_t fw_accept_policy_default(void);

// Apply the policy to a parsed image. FW_IMAGE_OK means "the metadata is
// acceptable"; the bytes themselves are verified later by esp_ota_end().
fw_image_err_t fw_image_accept(const fw_image_t *img,
                               const fw_accept_policy_t *pol);

// Read `len` bytes from the image at `offset`.
typedef bool (*fw_read_fn)(void *ctx, uint32_t offset, void *dst, size_t len);

// Walk the segment table to measure an image exactly, the same way the
// bootloader does. Used for the running partition (whose length is not stored
// anywhere) and reusable for a flashed candidate.
//
// `capacity` is the size of the partition that holds it. On success `body_bytes`
// is the image up to the end of the last segment and `total_bytes` includes the
// checksum padding and the appended SHA-256 when present.
fw_image_err_t fw_image_measure(fw_read_fn read, void *ctx, uint32_t capacity,
                                fw_image_t *img, uint32_t *body_bytes,
                                uint32_t *total_bytes);

// Align a length up to the 16-byte boundary the image format uses.
uint32_t fw_image_align16(uint32_t value);
