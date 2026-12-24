#include "fw_meta.h"

#include <string.h>

/* ------------------------------------------------------------- accessors */

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t) ((uint16_t) p[0] | ((uint16_t) p[1] << 8));
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) |
           ((uint32_t) p[3] << 24);
}

// Copy a fixed-size, NUL-terminated field out of the image. Fails when the
// build did not terminate it inside its own field, which no real image does
// and which would otherwise leak bytes of the next field into a version string.
static bool copy_field(const uint8_t *src, size_t field_len, char *dst,
                       size_t dst_len) {
    const size_t n = strnlen((const char *) src, field_len);

    if (n == field_len) {
        return false;
    }

    if (dst_len > 0U) {
        const size_t copy = (n < dst_len - 1U) ? n : dst_len - 1U;
        memcpy(dst, src, copy);
        dst[copy] = '\0';
    }

    return true;
}

/* --------------------------------------------------------------- version */

static bool digits(const char *text, size_t *at, uint16_t *out) {
    size_t i = *at;
    uint32_t value = 0U;
    size_t count = 0U;

    while (text[i] >= '0' && text[i] <= '9') {
        if (count == 5U) {
            return false; // absurdly long: not a version we should trust
        }
        value = value * 10U + (uint32_t) (text[i] - '0');
        if (value > 65535U) {
            return false;
        }
        count++;
        i++;
    }

    if (count == 0U) {
        return false;
    }

    *at = i;
    *out = (uint16_t) value;
    return true;
}

static bool part_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
}

bool fw_version_parse(const char *text, fw_version_t *out) {
    fw_version_t v;

    if (out != NULL) {
        memset(&v, 0, sizeof(v));
    } else {
        return false;
    }

    if (text == NULL) {
        *out = v;
        return false;
    }

    size_t i = 0U;

    if (text[i] == 'v' || text[i] == 'V') {
        i++;
    }

    size_t at = i;
    if (!digits(text, &at, &v.major) || text[at] != '.') {
        *out = v;
        return false;
    }
    at++;

    if (!digits(text, &at, &v.minor) || text[at] != '.') {
        *out = v;
        return false;
    }
    at++;

    if (!digits(text, &at, &v.patch)) {
        *out = v;
        return false;
    }

    if (text[at] == '-') {
        at++;
        size_t n = 0U;
        while (part_char(text[at]) && text[at] != '+') {
            if (text[at] == '-' && n == 0U) {
                break; // "-" with nothing before it is not a prerelease
            }
            if (n < sizeof(v.prerelease) - 1U) {
                v.prerelease[n] = text[at];
            }
            n++;
            at++;
        }
        if (n == 0U || n > sizeof(v.prerelease) - 1U) {
            *out = v;
            return false;
        }
        v.prerelease[n] = '\0';
    }

    if (text[at] == '+') {
        // Build metadata is explicitly not part of precedence; skip it.
        at++;
        while (part_char(text[at])) {
            at++;
        }
    }

    if (text[at] != '\0') {
        *out = v;
        return false;
    }

    v.valid = true;
    *out = v;
    return true;
}

int fw_version_compare(const fw_version_t *a, const fw_version_t *b) {
    if (a == NULL || b == NULL || !a->valid || !b->valid) {
        return 0; // "unknown"; callers must test valid, not this result
    }

    if (a->major != b->major) {
        return (a->major < b->major) ? -1 : 1;
    }
    if (a->minor != b->minor) {
        return (a->minor < b->minor) ? -1 : 1;
    }
    if (a->patch != b->patch) {
        return (a->patch < b->patch) ? -1 : 1;
    }

    const bool a_pre = a->prerelease[0] != '\0';
    const bool b_pre = b->prerelease[0] != '\0';

    if (a_pre != b_pre) {
        return a_pre ? -1 : 1; // 1.7.3-rc1 sorts before 1.7.3
    }

    if (!a_pre) {
        return 0;
    }

    const int cmp = strcmp(a->prerelease, b->prerelease);
    return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
}

static size_t write_num(char *out, size_t len, size_t at, uint16_t value) {
    char digits_buf[5];
    size_t n = 0U;

    do {
        digits_buf[n++] = (char) ('0' + (value % 10U));
        value = (uint16_t) (value / 10U);
    } while (value != 0U && n < sizeof(digits_buf));

    for (size_t i = 0U; i < n; i++) {
        if (at + i < len) {
            out[at + i] = digits_buf[n - 1U - i];
        }
    }

    return at + n;
}

size_t fw_version_write(const fw_version_t *v, char *out, size_t len) {
    if (v == NULL || out == NULL || len == 0U) {
        return 0U;
    }

    out[0] = '\0';

    if (!v->valid) {
        return 0U;
    }

    size_t at = write_num(out, len, 0U, v->major);
    if (at < len) {
        out[at++] = '.';
    }
    at = write_num(out, len, at, v->minor);
    if (at < len) {
        out[at++] = '.';
    }
    at = write_num(out, len, at, v->patch);

    if (v->prerelease[0] != '\0') {
        if (at < len) {
            out[at++] = '-';
        }
        for (size_t i = 0U; v->prerelease[i] != '\0'; i++) {
            if (at < len) {
                out[at++] = v->prerelease[i];
            }
        }
    }

    if (at < len) {
        out[at] = '\0';
    } else {
        out[len - 1U] = '\0';
    }

    return at;
}

/* ----------------------------------------------------------------- image */

const char *fw_image_err_key(fw_image_err_t err) {
    switch (err) {
    case FW_IMAGE_OK:              return "ok";
    case FW_IMAGE_ERR_SHORT:       return "too_short";
    case FW_IMAGE_ERR_MAGIC:       return "not_an_image";
    case FW_IMAGE_ERR_SEGMENTS:    return "bad_segment_count";
    case FW_IMAGE_ERR_HEADER:      return "bad_header";
    case FW_IMAGE_ERR_DESC_MAGIC:  return "no_app_descriptor";
    case FW_IMAGE_ERR_DESC_TEXT:   return "bad_descriptor_text";
    case FW_IMAGE_ERR_SEGMENT:     return "bad_segment";
    case FW_IMAGE_ERR_SIZE:        return "image_too_large";
    case FW_IMAGE_ERR_READ:        return "read_failed";
    case FW_IMAGE_ERR_CHIP:        return "wrong_target";
    case FW_IMAGE_ERR_FLASH_MODE:  return "flash_mode_mismatch";
    case FW_IMAGE_ERR_NO_HASH:     return "no_integrity_hash";
    case FW_IMAGE_ERR_VERSION:     return "no_version";
    case FW_IMAGE_ERR_PROJECT:     return "wrong_product";
    default:                       return "unknown";
    }
}

const char *fw_image_err_text(fw_image_err_t err) {
    switch (err) {
    case FW_IMAGE_OK:
        return "the image looks valid";
    case FW_IMAGE_ERR_SHORT:
        return "the file is too small to be a firmware image";
    case FW_IMAGE_ERR_MAGIC:
        return "this is not an ESP32 application image";
    case FW_IMAGE_ERR_SEGMENTS:
        return "the image header declares an impossible number of segments";
    case FW_IMAGE_ERR_HEADER:
        return "the image header is malformed";
    case FW_IMAGE_ERR_DESC_MAGIC:
        return "the image carries no application descriptor";
    case FW_IMAGE_ERR_DESC_TEXT:
        return "the application descriptor is malformed";
    case FW_IMAGE_ERR_SEGMENT:
        return "a segment header in the image is malformed";
    case FW_IMAGE_ERR_SIZE:
        return "the image does not fit in the application slot";
    case FW_IMAGE_ERR_READ:
        return "the image could not be read back";
    case FW_IMAGE_ERR_CHIP:
        return "the image was built for a different chip";
    case FW_IMAGE_ERR_FLASH_MODE:
        return "the image uses a different SPI flash mode";
    case FW_IMAGE_ERR_NO_HASH:
        return "the image has no checksum to verify it against";
    case FW_IMAGE_ERR_VERSION:
        return "the image does not declare a usable version";
    case FW_IMAGE_ERR_PROJECT:
        return "the image belongs to a different project";
    default:
        return "unknown validation error";
    }
}

uint32_t fw_image_align16(uint32_t value) {
    return (value + 15U) & ~15U;
}

fw_image_err_t fw_image_parse(const void *head, size_t len, fw_image_t *out) {
    if (out == NULL) {
        return FW_IMAGE_ERR_SHORT;
    }

    memset(out, 0, sizeof(*out));

    if (head == NULL || len < FW_IMAGE_MIN_HEAD_BYTES) {
        return FW_IMAGE_ERR_SHORT;
    }

    const uint8_t *p = (const uint8_t *) head;

    if (p[0] != 0xE9U) {
        return FW_IMAGE_ERR_MAGIC;
    }

    const uint8_t segment_count = p[1];
    const uint8_t spi_mode = p[2];
    const uint8_t spi_speed = (uint8_t) (p[3] & 0x0FU);
    const uint8_t spi_size = (uint8_t) (p[3] >> 4);

    if (segment_count == 0U || segment_count > FW_IMAGE_MAX_SEGMENTS) {
        return FW_IMAGE_ERR_SEGMENTS;
    }

    if (spi_mode > 5U || spi_size > 7U ||
        (spi_speed > 3U && spi_speed != 0x0FU)) {
        return FW_IMAGE_ERR_HEADER;
    }

    // hash_appended is a boolean in the format; anything else is a corrupt
    // header rather than a legacy image.
    if (p[23] > 1U) {
        return FW_IMAGE_ERR_HEADER;
    }

    out->segment_count = segment_count;
    out->spi_mode = spi_mode;
    out->spi_speed = spi_speed;
    out->spi_size = spi_size;
    out->entry_addr = rd_u32(&p[4]);
    out->chip_id = rd_u16(&p[12]);
    out->min_chip_rev_full = rd_u16(&p[15]);
    out->max_chip_rev_full = rd_u16(&p[17]);
    out->hash_appended = p[23] == 1U;

    if (out->entry_addr == 0U) {
        return FW_IMAGE_ERR_HEADER;
    }

    const uint8_t *d = &p[FW_APP_DESC_OFFSET];

    if (rd_u32(&d[0]) != FW_IMAGE_DESC_MAGIC) {
        return FW_IMAGE_ERR_DESC_MAGIC;
    }

    out->desc.secure_version = rd_u32(&d[4]);
    out->desc.spi_flash_mode = d[181];

    if (!copy_field(&d[16], 32U, out->desc.version,
                    sizeof(out->desc.version)) ||
        !copy_field(&d[48], 32U, out->desc.project,
                    sizeof(out->desc.project)) ||
        !copy_field(&d[80], 16U, out->desc.time, sizeof(out->desc.time)) ||
        !copy_field(&d[96], 16U, out->desc.date, sizeof(out->desc.date)) ||
        !copy_field(&d[112], 32U, out->desc.idf_ver,
                    sizeof(out->desc.idf_ver))) {
        return FW_IMAGE_ERR_DESC_TEXT;
    }

    memcpy(out->desc.elf_sha256, &d[144], sizeof(out->desc.elf_sha256));
    out->has_desc = true;

    return FW_IMAGE_OK;
}

fw_accept_policy_t fw_accept_policy_default(void) {
    fw_accept_policy_t pol;

    memset(&pol, 0, sizeof(pol));
    pol.check_chip = true;
    pol.check_flash_mode = true;
    pol.require_hash = true;
    pol.require_version = true;
    pol.require_project = true;
    pol.expected_chip = FW_TARGET_CHIP_ID;
    pol.expected_flash_mode = 0U;

    memcpy(pol.expected_project, FW_PROJECT_NAME, sizeof(FW_PROJECT_NAME));

    return pol;
}

fw_image_err_t fw_image_accept(const fw_image_t *img,
                               const fw_accept_policy_t *pol) {
    if (img == NULL || pol == NULL) {
        return FW_IMAGE_ERR_SHORT;
    }

    // An application image always carries a descriptor; without it there is no
    // version and no project to check against.
    if ((pol->require_version || pol->require_project) && !img->has_desc) {
        return FW_IMAGE_ERR_DESC_MAGIC;
    }

    if (pol->check_chip && img->chip_id != pol->expected_chip) {
        return FW_IMAGE_ERR_CHIP;
    }

    // The flash mode is only meaningful when both sides declare one.
    if (pol->check_flash_mode && img->has_desc && pol->expected_flash_mode > 0U &&
        img->desc.spi_flash_mode != pol->expected_flash_mode) {
        return FW_IMAGE_ERR_FLASH_MODE;
    }

    // Without the appended SHA-256 there is nothing for esp_ota_end() to check,
    // so a corrupted transfer could be accepted.
    if (pol->require_hash && !img->hash_appended) {
        return FW_IMAGE_ERR_NO_HASH;
    }

    if (pol->require_version) {
        fw_version_t v;
        if (!fw_version_parse(img->desc.version, &v)) {
            return FW_IMAGE_ERR_VERSION;
        }
    }

    if (pol->require_project &&
        strcmp(img->desc.project, pol->expected_project) != 0) {
        return FW_IMAGE_ERR_PROJECT;
    }

    return FW_IMAGE_OK;
}

fw_image_err_t fw_image_measure(fw_read_fn read, void *ctx, uint32_t capacity,
                                fw_image_t *img, uint32_t *body_bytes,
                                uint32_t *total_bytes) {
    if (read == NULL) {
        return FW_IMAGE_ERR_READ;
    }

    uint8_t head[FW_IMAGE_MIN_HEAD_BYTES];

    if (!read(ctx, 0U, head, sizeof(head))) {
        return FW_IMAGE_ERR_READ;
    }

    fw_image_t parsed;
    fw_image_err_t err = fw_image_parse(head, sizeof(head), &parsed);

    if (err != FW_IMAGE_OK) {
        return err;
    }

    if (capacity < FW_IMAGE_MIN_HEAD_BYTES) {
        return FW_IMAGE_ERR_SIZE;
    }

    uint32_t offset = FW_IMAGE_HEADER_SIZE;

    for (uint8_t i = 0U; i < parsed.segment_count; i++) {
        if (offset > capacity || capacity - offset < 8U) {
            return FW_IMAGE_ERR_SIZE;
        }

        uint8_t seg[8];
        if (!read(ctx, offset, seg, sizeof(seg))) {
            return FW_IMAGE_ERR_READ;
        }

        const uint32_t data_len = rd_u32(&seg[4]);

        // A segment always has a body, is 4-byte aligned, and has to fit.
        if (data_len == 0U || (data_len % 4U) != 0U) {
            return FW_IMAGE_ERR_SEGMENT;
        }

        if (data_len > capacity || offset + 8U > capacity ||
            data_len > capacity - offset - 8U) {
            return FW_IMAGE_ERR_SIZE;
        }

        offset += 8U + data_len;
    }

    const uint32_t total =
            fw_image_align16(offset + 1U) +
            (parsed.hash_appended ? 32U : 0U);

    if (total > capacity) {
        return FW_IMAGE_ERR_SIZE;
    }

    if (img != NULL) {
        *img = parsed;
    }
    if (body_bytes != NULL) {
        *body_bytes = offset;
    }
    if (total_bytes != NULL) {
        *total_bytes = total;
    }

    return FW_IMAGE_OK;
}
