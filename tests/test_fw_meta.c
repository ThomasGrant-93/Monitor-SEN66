/*
 * Host tests for the firmware identity and image validation module
 * (main/fw_meta.c).
 *
 * Pure C: no ESP-IDF, no LVGL, no board. This is where "wrong target",
 * "wrong product", "no version", "no integrity hash" and "does not fit" are
 * checked, because on the device they would each cost a flash cycle.
 *
 * What is NOT here: esp_ota_end()'s SHA-256 verification over the written
 * slot (that needs the flash and the IDF) and anything that actually runs on
 * the panel.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fw_meta.h"

static int s_failures;
static int s_checks;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        s_checks++;                                                           \
        if (!(cond)) {                                                        \
            s_failures++;                                                     \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

// -----------------------------------------------------------------------------
// Version parsing and ordering
// -----------------------------------------------------------------------------

static void test_version_parse(void) {
    printf("version: parsing\n");

    fw_version_t v;

    CHECK(fw_version_parse("1.7.3", &v) && v.valid, "1.7.3 should parse");
    CHECK(v.major == 1 && v.minor == 7 && v.patch == 3, "1.7.3 parts");
    CHECK(v.prerelease[0] == '\0', "1.7.3 has no prerelease");

    CHECK(fw_version_parse("v1.7.3", &v) && v.valid, "a leading v is accepted");
    CHECK(fw_version_parse("1.7.3-rc1", &v) && v.valid, "1.7.3-rc1");
    CHECK(strcmp(v.prerelease, "rc1") == 0, "prerelease text");
    CHECK(fw_version_parse("1.7.3+build5", &v) && v.valid, "build metadata");
    CHECK(v.prerelease[0] == '\0', "build metadata is not a prerelease");
    CHECK(fw_version_parse("1.7.3-rc1+build5", &v) && v.valid, "both");
    CHECK(strcmp(v.prerelease, "rc1") == 0, "prerelease with metadata");

    // The exact string the IDF build used to stamp into the descriptor before
    // PROJECT_VER was wired to version.h. It is NOT a version, and telling
    // "not a version" apart from "version 0.0.0" is the whole point.
    CHECK(!fw_version_parse("8dd4974-dirty", &v), "a git revision is not a version");
    CHECK(!v.valid, "an unparseable string leaves valid == false");

    CHECK(!fw_version_parse("", &v), "empty");
    CHECK(!fw_version_parse("1", &v), "one part");
    CHECK(!fw_version_parse("1.7", &v), "two parts");
    CHECK(!fw_version_parse("1.7.", &v), "trailing dot");
    CHECK(!fw_version_parse("1.7.3 ", &v), "trailing space");
    CHECK(!fw_version_parse("1.7.3-", &v), "empty prerelease");
    CHECK(!fw_version_parse("1.7.3.4", &v), "four parts");
    CHECK(!fw_version_parse(NULL, &v), "NULL");

    CHECK(fw_version_parse("0.0.0", &v) && v.valid, "0.0.0 is a version");
}

static void test_version_compare(void) {
    printf("version: ordering\n");

    fw_version_t a, b;

    fw_version_parse("1.7.3", &a);
    fw_version_parse("1.7.3", &b);
    CHECK(fw_version_compare(&a, &b) == 0, "equal");

    fw_version_parse("1.7.4", &b);
    CHECK(fw_version_compare(&a, &b) < 0, "patch");
    CHECK(fw_version_compare(&b, &a) > 0, "patch, reversed");

    fw_version_parse("1.8.0", &b);
    CHECK(fw_version_compare(&a, &b) < 0, "minor ignores patch");

    fw_version_parse("2.0.0", &b);
    CHECK(fw_version_compare(&a, &b) < 0, "major");
    CHECK(fw_version_compare(&b, &a) > 0, "major, reversed");

    // A prerelease belongs BEFORE the release it leads to.
    fw_version_parse("1.7.3-rc1", &a);
    fw_version_parse("1.7.3", &b);
    CHECK(fw_version_compare(&a, &b) < 0, "prerelease sorts first");
    CHECK(fw_version_compare(&b, &a) > 0, "release sorts last");

    fw_version_parse("1.7.3-rc2", &b);
    CHECK(fw_version_compare(&a, &b) < 0, "rc1 before rc2");
}

static void test_version_write(void) {
    printf("version: rendering\n");

    fw_version_t v;
    char out[FW_VERSION_TEXT_MAX];

    fw_version_parse("1.7.3", &v);
    CHECK(fw_version_write(&v, out, sizeof(out)) == 5, "length");
    CHECK(strcmp(out, "1.7.3") == 0, "round trip");

    fw_version_parse("v2.10.0-rc1", &v);
    fw_version_write(&v, out, sizeof(out));
    CHECK(strcmp(out, "2.10.0-rc1") == 0, "round trip with prerelease");

    // A buffer that is too small must truncate and stay terminated rather than
    // spill into whatever follows it.
    fw_version_parse("1.7.3", &v);
    char small[4];
    fw_version_write(&v, small, sizeof(small));
    CHECK(small[3] == '\0', "truncated but terminated");
    CHECK(strncmp(small, "1.7", 3) == 0, "truncated prefix");
}

// -----------------------------------------------------------------------------
// A synthetic application image
//
// Same field layout as the real thing: 24-byte header, segment table, and the
// app descriptor 0x20 bytes in. The tests build one and then ask the module
// the questions the OTA path asks.
// -----------------------------------------------------------------------------

#define FAKE_SEG_BYTES 288U

typedef struct {
    uint8_t data[1024];
    uint32_t len;
} fake_image_t;

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t) (v & 0xFFU);
    p[1] = (uint8_t) (v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v & 0xFFU);
    p[1] = (uint8_t) ((v >> 8) & 0xFFU);
    p[2] = (uint8_t) ((v >> 16) & 0xFFU);
    p[3] = (uint8_t) ((v >> 24) & 0xFFU);
}

static uint32_t build_image(fake_image_t *img, uint8_t segments, bool hash,
                            uint16_t chip, const char *project,
                            const char *version, uint8_t flash_mode) {
    memset(img, 0, sizeof(*img));

    uint8_t *p = img->data;

    p[0] = 0xE9U;                          // magic
    p[1] = segments;                       // segment count
    p[2] = 0x02U;                          // DIO
    p[3] = (uint8_t) ((2U << 4) | 0U);     // flash size 2, speed 0
    put_u32(&p[4], 0x40080000U);           // entry address
    put_u32(&p[8], 0U);
    put_u16(&p[12], chip);                 // chip id
    put_u16(&p[15], 0U);                   // min rev
    put_u16(&p[17], 199U);                 // max rev
    p[23] = hash ? 1U : 0U;                // hash appended

    // The segment table, and the data of every segment (filled with a pattern).
    uint32_t offset = FW_IMAGE_HEADER_SIZE;
    for (uint8_t i = 0U; i < segments; i++) {
        put_u32(&p[offset], 0x3FC80000U + i); // load address
        put_u32(&p[offset + 4], FAKE_SEG_BYTES);
        memset(&p[offset + 8], 0xAA, FAKE_SEG_BYTES);
        offset += 8U + FAKE_SEG_BYTES;
    }

    // The app descriptor lives INSIDE the first segment's data, which is where
    // a real image has it (the first segment is .rodata and the descriptor is
    // its first 256 bytes). Writing it after the segments is not a shortcut:
    // writing it first would have it overwritten by them, exactly as it would
    // in a real image whose layout did not match.
    uint8_t *d = &p[FW_APP_DESC_OFFSET];
    put_u32(&d[0], FW_IMAGE_DESC_MAGIC);
    put_u32(&d[4], 0U);                    // secure version
    snprintf((char *) &d[16], 32, "%s", version);
    snprintf((char *) &d[48], 32, "%s", project);
    snprintf((char *) &d[80], 16, "12:00:00");
    snprintf((char *) &d[96], 16, "Jan  1 2026");
    snprintf((char *) &d[112], 32, "v6.1");
    for (uint32_t i = 0; i < 32U; i++) {
        d[144U + i] = (uint8_t) i;
    }
    d[181] = flash_mode;

    const uint32_t total = fw_image_align16(offset + 1U) + (hash ? 32U : 0U);

    // Whatever the appended hash would be: the module only measures it.
    for (uint32_t i = 0; i < 32U; i++) {
        p[total - 32U + i] = (uint8_t) (0xF0U + i);
    }

    img->len = total;
    return total;
}

static bool fake_read(void *ctx, uint32_t offset, void *dst, size_t len) {
    const fake_image_t *img = (const fake_image_t *) ctx;

    if (offset + len > img->len) {
        return false;
    }

    memcpy(dst, &img->data[offset], len);
    return true;
}

static void test_image_parse(void) {
    printf("image: header and descriptor\n");

    fake_image_t img;
    fw_image_t parsed;

    build_image(&img, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);

    CHECK(fw_image_parse(img.data, sizeof(img.data), &parsed) == FW_IMAGE_OK,
          "a well formed image parses");
    CHECK(parsed.segment_count == 2U, "segment count");
    CHECK(parsed.chip_id == FW_TARGET_CHIP_ID, "chip id");
    CHECK(parsed.hash_appended, "hash flag");
    CHECK(parsed.has_desc, "descriptor found");
    CHECK(strcmp(parsed.desc.version, "1.7.3") == 0, "version");
    CHECK(strcmp(parsed.desc.project, FW_PROJECT_NAME) == 0, "project");
    CHECK(strcmp(parsed.desc.idf_ver, "v6.1") == 0, "idf version");
    CHECK(parsed.desc.spi_flash_mode == 1U, "flash mode");

    // Not an ESP image at all (a .json, a truncated download...).
    uint8_t copy[sizeof(img.data)];
    memcpy(copy, img.data, sizeof(copy));
    copy[0] = 0x00U;
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_MAGIC,
          "bad magic");

    // Too short to hold the descriptor.
    CHECK(fw_image_parse(img.data, 64U, &parsed) == FW_IMAGE_ERR_SHORT,
          "short buffer");
    CHECK(fw_image_parse(NULL, sizeof(img.data), &parsed) == FW_IMAGE_ERR_SHORT,
          "NULL buffer");

    // An impossible segment count.
    memcpy(copy, img.data, sizeof(copy));
    copy[1] = 0U;
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_SEGMENTS,
          "zero segments");
    memcpy(copy, img.data, sizeof(copy));
    copy[1] = (uint8_t) (FW_IMAGE_MAX_SEGMENTS + 1U);
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_SEGMENTS,
          "too many segments");

    // Fields the format does not allow.
    memcpy(copy, img.data, sizeof(copy));
    copy[23] = 2U;
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_HEADER,
          "hash flag neither 0 nor 1");
    memcpy(copy, img.data, sizeof(copy));
    put_u32(&copy[4], 0U);
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_HEADER,
          "zero entry address");

    // Missing descriptor magic.
    memcpy(copy, img.data, sizeof(copy));
    put_u32(&copy[FW_APP_DESC_OFFSET], 0x12345678U);
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_DESC_MAGIC,
          "no descriptor");

    // A descriptor field with no terminator inside its own field would leak
    // the next field into a version string.
    memcpy(copy, img.data, sizeof(copy));
    memset(&copy[FW_APP_DESC_OFFSET + 16], 'A', 32U);
    CHECK(fw_image_parse(copy, sizeof(copy), &parsed) == FW_IMAGE_ERR_DESC_TEXT,
          "unterminated version field");
}

static void test_image_accept(void) {
    printf("image: acceptance policy\n");

    fake_image_t img;
    fw_image_t parsed;
    fw_accept_policy_t pol = fw_accept_policy_default();

    build_image(&img, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);
    fw_image_parse(img.data, sizeof(img.data), &parsed);

    CHECK(fw_image_accept(&parsed, &pol) == FW_IMAGE_OK, "the default policy accepts it");

    // Hardware.
    fake_image_t other;
    fw_image_t other_parsed;
    build_image(&other, 2U, true, 0x0000U, FW_PROJECT_NAME, "1.7.3", 1U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &pol) == FW_IMAGE_ERR_CHIP,
          "another chip is refused");

    // Flash mode: only comparable when both sides declare one, so a policy
    // that does not know (0) must not reject anything. fw_accept_policy_default
    // leaves it at 0 on purpose; the IDF glue fills it in from the running
    // application (fw_ota.c), which is the "known" case below.
    build_image(&other, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 4U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &pol) == FW_IMAGE_OK,
          "an unknown flash mode accepts any");

    fw_accept_policy_t known = pol;
    known.expected_flash_mode = 1U;
    CHECK(fw_image_accept(&other_parsed, &known) == FW_IMAGE_ERR_FLASH_MODE,
          "a known flash mode is compared");
    build_image(&other, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &known) == FW_IMAGE_OK,
          "the same flash mode is accepted");

    // Product.
    build_image(&other, 2U, true, FW_TARGET_CHIP_ID, "another_project", "1.7.3", 1U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &pol) == FW_IMAGE_ERR_PROJECT,
          "another project is refused");

    // Integrity: without the appended SHA-256 there is nothing to verify.
    build_image(&other, 2U, false, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &pol) == FW_IMAGE_ERR_NO_HASH,
          "an image with no hash is refused");

    // Version.
    build_image(&other, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME,
                "8dd4974-dirty", 1U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &pol) == FW_IMAGE_ERR_VERSION,
          "a descriptor that is not a version is refused");

    build_image(&other, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "", 1U);
    fw_image_parse(other.data, sizeof(other.data), &other_parsed);
    CHECK(fw_image_accept(&other_parsed, &pol) == FW_IMAGE_ERR_VERSION,
          "an empty version is refused");

    CHECK(fw_image_accept(NULL, &pol) == FW_IMAGE_ERR_SHORT, "NULL image");
    CHECK(fw_image_accept(&parsed, NULL) == FW_IMAGE_ERR_SHORT, "NULL policy");
}

static void test_image_measure(void) {
    printf("image: measuring the slot contents\n");

    fake_image_t img;
    fw_image_t parsed;
    uint32_t body = 0U;
    uint32_t total = 0U;

    const uint32_t built =
            build_image(&img, 2U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME,
                        "1.7.3", 1U);

    CHECK(fw_image_measure(fake_read, &img, (uint32_t) sizeof(img.data), &parsed,
                           &body, &total) == FW_IMAGE_OK,
          "measure succeeds");
    CHECK(total == built, "the measured total is the image length");
    CHECK(total == fw_image_align16(body + 1U) + 32U, "body, checksum and hash");
    CHECK(strcmp(parsed.desc.version, "1.7.3") == 0, "measure also parses");

    // Exactly the capacity is fine, one byte less is not: this is the check
    // that decides whether a file can be written before anything is erased.
    const uint32_t exact = built;
    CHECK(fw_image_measure(fake_read, &img, exact, &parsed, &body, &total) ==
          FW_IMAGE_OK, "exactly the capacity fits");
    CHECK(fw_image_measure(fake_read, &img, exact - 1U, &parsed, &body,
                           &total) == FW_IMAGE_ERR_SIZE,
          "one byte less does not fit");

    // Without the appended hash the image is 32 bytes shorter. The bootloader
    // accepts such an image; the acceptance policy is what refuses it, and
    // that is tested above.
    uint32_t no_hash_body = 0U;
    uint32_t no_hash_total = 0U;
    build_image(&img, 1U, false, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);
    CHECK(fw_image_measure(fake_read, &img, (uint32_t) sizeof(img.data), &parsed,
                           &no_hash_body, &no_hash_total) == FW_IMAGE_OK,
          "measure without a hash");
    CHECK(no_hash_total == fw_image_align16(no_hash_body + 1U),
          "no hash: the total stops at the checksum");

    // A segment whose length is not 4-byte aligned is corrupt.
    fake_image_t bad;
    build_image(&bad, 1U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);
    put_u32(&bad.data[FW_IMAGE_HEADER_SIZE + 4], FAKE_SEG_BYTES + 1U);
    CHECK(fw_image_measure(fake_read, &bad, (uint32_t) sizeof(bad.data), &parsed,
                           &body, &total) == FW_IMAGE_ERR_SEGMENT,
          "unaligned segment");

    // A segment that claims to be larger than the partition.
    build_image(&bad, 1U, true, FW_TARGET_CHIP_ID, FW_PROJECT_NAME, "1.7.3", 1U);
    put_u32(&bad.data[FW_IMAGE_HEADER_SIZE + 4], 0x00100000U);
    CHECK(fw_image_measure(fake_read, &bad, 4096U, &parsed, &body, &total) ==
          FW_IMAGE_ERR_SIZE, "a segment larger than the slot");

    // A read that fails is reported as a read error, not as a bad image: the
    // difference matters, because one is "try again" and the other is not.
    const fake_image_t empty = {{0}, 0U};
    CHECK(fw_image_measure(fake_read, (void *) &empty, 4096U, &parsed, &body,
                           &total) == FW_IMAGE_ERR_READ, "a failing read");
    CHECK(fw_image_measure(NULL, &img, 4096U, &parsed, &body, &total) ==
          FW_IMAGE_ERR_READ, "no read callback");
}

static void test_identity(void) {
    printf("identity: the constants agree with each other\n");

    // CFG_VERSION in settings.c is checked against the running firmware when a
    // candidate is validated, so the two numbers have to be the same one.
    CHECK(FW_CONFIG_SCHEMA == 1U, "the configuration schema is version 1");

    // The chip in the image header has to be the chip this build targets.
    CHECK(FW_TARGET_CHIP_ID == 0x0009U, "ESP32-S3 chip id");

    fw_version_t v;
    CHECK(fw_version_parse(FW_VERSION, &v) && v.valid,
          "APP_VERSION is a semantic version, which is what PROJECT_VER stamps "
          "into the image descriptor");
    CHECK(strcmp(FW_VERSION, APP_VERSION) == 0, "FW_VERSION is APP_VERSION");
    CHECK(FW_GIT_REV[0] != '\0', "the revision is never empty");
    CHECK(FW_BUILD_TYPE[0] != '\0', "the build type is never empty");
    CHECK(FW_PROJECT_NAME[0] != '\0', "the project name is never empty");
    CHECK(fw_image_align16(1U) == 16U, "align16(1)");
    CHECK(fw_image_align16(16U) == 16U, "align16(16)");
    CHECK(fw_image_align16(17U) == 32U, "align16(17)");
}

static void test_error_texts(void) {
    printf("errors: every code has usable text\n");

    for (int i = 0; i < FW_IMAGE_ERR_COUNT; i++) {
        const char *key = fw_image_err_key((fw_image_err_t) i);
        const char *text = fw_image_err_text((fw_image_err_t) i);

        CHECK(key != NULL && key[0] != '\0', "code %d has a key", i);
        CHECK(text != NULL && text[0] != '\0', "code %d has text", i);
        CHECK(strcmp(key, "unknown") != 0 || i == FW_IMAGE_ERR_COUNT,
              "code %d has a specific key", i);
    }
}

int main(void) {
    printf("fw_meta tests\n");

    test_version_parse();
    test_version_compare();
    test_version_write();
    test_image_parse();
    test_image_accept();
    test_image_measure();
    test_identity();
    test_error_texts();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
