#include "rescue_ota.h"
#include "rescue_config.h"
#include "rescue_oled.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "psa/crypto.h"

static const char *TAG = "rescue_ota";

#define OTA_HEADER_CAPTURE_LEN \
    (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

typedef struct {
    bool                   active;
    bool                   busy;
    const esp_partition_t *part;
    char                   slot[8];
    size_t                 total_size;
    size_t                 received;
    size_t                 erased_up_to;
    uint32_t               chunk_size;
    char                   expected_sha256[65];
    int64_t                last_activity_us;
} ota_session_t;

static SemaphoreHandle_t s_mtx = NULL;
static uint32_t          s_flash_size_bytes = 0;
static ota_session_t     s_sess;
static uint8_t           s_verify_buf[4096];

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
}

static void set_err(int *http_code, char *err_buf, size_t err_len, int code, const char *msg)
{
    if (http_code) {
        *http_code = code;
    }
    copy_str(err_buf, err_len, msg);
}

static uint64_t decode_image_flash_size(uint8_t spi_size)
{
    if (spi_size >= ESP_IMAGE_FLASH_SIZE_MAX || spi_size > 7) {
        return UINT64_MAX;
    }
    return 1ULL << (20U + spi_size);
}

static bool is_valid_hex64(const char *s)
{
    if (!s) {
        return false;
    }
    for (size_t i = 0; i < 64; ++i) {
        if (s[i] == '\0' || !isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return s[64] == '\0';
}

static void to_lower_hex64(const char *src, char dst[65])
{
    for (size_t i = 0; i < 64; ++i) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[64] = '\0';
}

static const char *slot_name_for_subtype(esp_partition_subtype_t st)
{
    if (st == ESP_PARTITION_SUBTYPE_APP_OTA_0) {
        return "ota_0";
    }
    if (st == ESP_PARTITION_SUBTYPE_APP_OTA_1) {
        return "ota_1";
    }
    return "unknown";
}

static const char *ota_state_str(esp_err_t rc, esp_ota_img_states_t st)
{
    if (rc != ESP_OK) {
        return "UNTRACKED";
    }
    switch (st) {
        case ESP_OTA_IMG_NEW:            return "NEW";
        case ESP_OTA_IMG_PENDING_VERIFY: return "PENDING_VERIFY";
        case ESP_OTA_IMG_VALID:          return "VALID";
        case ESP_OTA_IMG_INVALID:        return "INVALID";
        case ESP_OTA_IMG_ABORTED:        return "ABORTED";
        default:                         return "UNDEFINED";
    }
}

static void reset_session_locked(void)
{
    memset(&s_sess, 0, sizeof(s_sess));
}

static bool is_allowed_write_target(const esp_partition_t *part)
{
    if (!part) {
        return false;
    }
    if (part->type != ESP_PARTITION_TYPE_APP) {
        return false;
    }
    /* HARD-REFUSE writing to factory or currently running partition */
    if (part->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) {
        return false;
    }
    if (part->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_0 &&
        part->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_1) {
        return false;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running && running == part) {
        return false;
    }
    return true;
}

static bool validate_header_bytes(const uint8_t *data, size_t len, const char **err_msg)
{
    if (!data || len < sizeof(esp_image_header_t)) {
        *err_msg = "Firmware image header truncated";
        return false;
    }

    esp_image_header_t hdr;
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) {
        *err_msg = "Invalid ESP32 firmware magic (expected 0xE9)";
        return false;
    }
    if ((uint16_t)hdr.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        *err_msg = "Firmware chip ID mismatch (expected ESP32-S3)";
        return false;
    }
    const uint64_t img_flash = decode_image_flash_size(hdr.spi_size);
    if (img_flash == 0 || img_flash > (uint64_t)s_flash_size_bytes) {
        *err_msg = "Firmware flash size exceeds device flash";
        return false;
    }

    const size_t desc_off = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (len >= desc_off + sizeof(uint32_t)) {
        uint32_t app_magic = 0;
        memcpy(&app_magic, data + desc_off, sizeof(app_magic));
        if (app_magic != ESP_APP_DESC_MAGIC_WORD) {
            *err_msg = "Invalid app image (factory.bin rejected; use *_ota.bin)";
            return false;
        }
    }

    if (len >= OTA_HEADER_CAPTURE_LEN) {
        esp_app_desc_t desc;
        memcpy(&desc, data + desc_off, sizeof(desc));
        esp_err_t v = esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP, &hdr, &desc);
        if (v != ESP_OK) {
            *err_msg = (v == ESP_ERR_OTA_SPI_MODE_MISMATCH)
                           ? "Firmware SPI flash mode mismatch"
                           : "Firmware image invalid for this chip";
            return false;
        }
    }

    return true;
}

static bool validate_partition_image(const esp_partition_t *part,
                                     esp_app_desc_t *desc_out,
                                     uint32_t *img_len_out,
                                     const char **err_msg)
{
    if (!part) {
        *err_msg = "Partition not found";
        return false;
    }

    esp_image_header_t hdr;
    if (esp_partition_read(part, 0, &hdr, sizeof(hdr)) != ESP_OK) {
        *err_msg = "Failed to read partition header";
        return false;
    }
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) {
        *err_msg = "Invalid ESP32 firmware magic (expected 0xE9)";
        return false;
    }
    if ((uint16_t)hdr.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        *err_msg = "Firmware chip ID mismatch (expected ESP32-S3)";
        return false;
    }
    const uint64_t img_flash = decode_image_flash_size(hdr.spi_size);
    if (img_flash == 0 || img_flash > (uint64_t)s_flash_size_bytes) {
        *err_msg = "Firmware flash size exceeds device flash";
        return false;
    }

    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(part, &desc) != ESP_OK ||
        desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        *err_msg = "Invalid app image (factory.bin rejected; use *_ota.bin)";
        return false;
    }

    esp_err_t v = esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP, &hdr, &desc);
    if (v != ESP_OK) {
        *err_msg = (v == ESP_ERR_OTA_SPI_MODE_MISMATCH)
                       ? "Firmware SPI flash mode mismatch"
                       : "Firmware image invalid for this chip";
        return false;
    }

    const esp_partition_pos_t pos = {
        .offset = part->address,
        .size = part->size,
    };
    esp_image_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) != ESP_OK) {
        *err_msg = "Firmware image checksum/SHA verification failed";
        return false;
    }

    if (desc_out) {
        *desc_out = desc;
    }
    if (img_len_out) {
        *img_len_out = meta.image_len;
    }
    return true;
}

static bool compute_partition_sha256(const esp_partition_t *part, size_t total_size, char hex_out[65])
{
    psa_hash_operation_t op = psa_hash_operation_init();
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return false;
    }

    size_t offset = 0;
    while (offset < total_size) {
        size_t n = total_size - offset;
        if (n > sizeof(s_verify_buf)) {
            n = sizeof(s_verify_buf);
        }
        if (esp_partition_read(part, offset, s_verify_buf, n) != ESP_OK) {
            psa_hash_abort(&op);
            return false;
        }
        if (psa_hash_update(&op, s_verify_buf, n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return false;
        }
        offset += n;
    }

    uint8_t digest[32];
    size_t digest_len = 0;
    if (psa_hash_finish(&op, digest, sizeof(digest), &digest_len) != PSA_SUCCESS || digest_len != 32) {
        psa_hash_abort(&op);
        return false;
    }

    static const char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        hex_out[i * 2]     = HEX[digest[i] >> 4];
        hex_out[i * 2 + 1] = HEX[digest[i] & 0x0F];
    }
    hex_out[64] = '\0';
    return true;
}

void rescue_ota_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    memset(&s_sess, 0, sizeof(s_sess));
    (void)psa_crypto_init();

    if (esp_flash_get_size(NULL, &s_flash_size_bytes) != ESP_OK || s_flash_size_bytes == 0) {
        s_flash_size_bytes = 8U * 1024U * 1024U;
    }
    ESP_LOGI(TAG, "OTA engine ready (flash=%lu MB)",
             (unsigned long)(s_flash_size_bytes / (1024U * 1024U)));
}

uint32_t rescue_ota_flash_size_bytes(void)
{
    return s_flash_size_bytes;
}

bool rescue_ota_inspect_slot(esp_partition_subtype_t subtype, rescue_slot_info_t *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    copy_str(out->slot, sizeof(out->slot), slot_name_for_subtype(subtype));

    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_APP, subtype, NULL);
    if (!part) {
        copy_str(out->state, sizeof(out->state), "MISSING");
        return false;
    }

    out->present = true;
    out->part_size = part->size;
    copy_str(out->label, sizeof(out->label), part->label);

    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    esp_err_t st_rc = esp_ota_get_state_partition(part, &st);
    copy_str(out->state, sizeof(out->state), ota_state_str(st_rc, st));

    esp_app_desc_t desc;
    uint32_t img_len = 0;
    const char *err = NULL;
    if (validate_partition_image(part, &desc, &img_len, &err)) {
        out->valid = true;
        out->image_size = img_len;
        copy_str(out->version, sizeof(out->version), desc.version);
        copy_str(out->project, sizeof(out->project), desc.project_name);
        copy_str(out->date, sizeof(out->date), desc.date);
        copy_str(out->time, sizeof(out->time), desc.time);
    } else {
        out->valid = false;
    }
    return true;
}

const esp_partition_t *rescue_ota_find_bootable_app(char *slot_out, size_t slot_out_len)
{
    static const esp_partition_subtype_t candidates[2] = {
        ESP_PARTITION_SUBTYPE_APP_OTA_0,
        ESP_PARTITION_SUBTYPE_APP_OTA_1
    };
    for (size_t i = 0; i < 2; ++i) {
        rescue_slot_info_t info;
        if (rescue_ota_inspect_slot(candidates[i], &info) && info.valid) {
            const esp_partition_t *part =
                esp_partition_find_first(ESP_PARTITION_TYPE_APP, candidates[i], NULL);
            if (part) {
                copy_str(slot_out, slot_out_len, info.slot);
                return part;
            }
        }
    }
    return NULL;
}

bool rescue_ota_boot_slot(const char *slot_name, int *http_code, char *err_buf, size_t err_len)
{
    if (!slot_name || slot_name[0] == '\0') {
        set_err(http_code, err_buf, err_len, 400, "Missing slot");
        return false;
    }

    esp_partition_subtype_t st;
    if (strcasecmp(slot_name, "ota_0") == 0 || strcasecmp(slot_name, "app0") == 0) {
        st = ESP_PARTITION_SUBTYPE_APP_OTA_0;
    } else if (strcasecmp(slot_name, "ota_1") == 0 || strcasecmp(slot_name, "app1") == 0) {
        st = ESP_PARTITION_SUBTYPE_APP_OTA_1;
    } else {
        set_err(http_code, err_buf, err_len, 400, "Invalid slot (expected ota_0 or ota_1)");
        return false;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const bool busy = s_sess.busy;
    xSemaphoreGive(s_mtx);
    if (busy) {
        set_err(http_code, err_buf, err_len, 409, "OTA operation in progress");
        return false;
    }

    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_APP, st, NULL);
    const char *err = NULL;
    if (!validate_partition_image(part, NULL, NULL, &err)) {
        set_err(http_code, err_buf, err_len, 400, err ? err : "Selected slot is not bootable");
        return false;
    }

    esp_err_t rc = esp_ota_set_boot_partition(part);
    if (rc != ESP_OK) {
        set_err(http_code, err_buf, err_len, 500, "esp_ota_set_boot_partition failed");
        return false;
    }

    ESP_LOGI(TAG, "Boot partition switched to %s (%s)", part->label, slot_name_for_subtype(st));
    return true;
}

void rescue_ota_get_status(rescue_ota_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    out->active = s_sess.active;
    copy_str(out->slot, sizeof(out->slot), s_sess.slot);
    out->total_size = s_sess.total_size;
    out->received = s_sess.received;
    out->chunk_size = s_sess.chunk_size ? s_sess.chunk_size : RESCUE_OTA_DEFAULT_CHUNK;
    copy_str(out->sha256, sizeof(out->sha256), s_sess.expected_sha256);
    xSemaphoreGive(s_mtx);
}

bool rescue_ota_begin(const char *slot_req,
                      uint64_t total_size,
                      const char *sha256_hex,
                      uint32_t req_chunk,
                      rescue_ota_begin_resp_t *resp,
                      int *http_code,
                      char *err_buf,
                      size_t err_len)
{
    if (!resp) {
        set_err(http_code, err_buf, err_len, 500, "Internal error");
        return false;
    }
    memset(resp, 0, sizeof(*resp));

    if (total_size < RESCUE_OTA_MIN_SIZE) {
        set_err(http_code, err_buf, err_len, 400, "Firmware size must be >= 4096 bytes");
        return false;
    }
    if (!is_valid_hex64(sha256_hex)) {
        set_err(http_code, err_buf, err_len, 400, "Invalid sha256 (expected 64 hex chars)");
        return false;
    }

    if (slot_req && strcasecmp(slot_req, "factory") == 0) {
        set_err(http_code, err_buf, err_len, 403, "Refusing to write immutable factory partition");
        return false;
    }

    esp_partition_subtype_t target_st = ESP_PARTITION_SUBTYPE_APP_OTA_0;
    if (!slot_req || slot_req[0] == '\0' || strcasecmp(slot_req, "auto") == 0 ||
        strcasecmp(slot_req, "ota_0") == 0 || strcasecmp(slot_req, "app0") == 0) {
        target_st = ESP_PARTITION_SUBTYPE_APP_OTA_0;
    } else if (strcasecmp(slot_req, "ota_1") == 0 || strcasecmp(slot_req, "app1") == 0) {
        target_st = ESP_PARTITION_SUBTYPE_APP_OTA_1;
    } else {
        set_err(http_code, err_buf, err_len, 400, "Invalid target slot (use auto, ota_0, or ota_1)");
        return false;
    }

    const esp_partition_t *target = esp_partition_find_first(ESP_PARTITION_TYPE_APP, target_st, NULL);
    if (!target && (!slot_req || slot_req[0] == '\0' || strcasecmp(slot_req, "auto") == 0)) {
        target_st = ESP_PARTITION_SUBTYPE_APP_OTA_1;
        target = esp_partition_find_first(ESP_PARTITION_TYPE_APP, target_st, NULL);
    }

    if (!is_allowed_write_target(target)) {
        set_err(http_code, err_buf, err_len, 403, "Target partition is not writable");
        return false;
    }
    if (total_size > (uint64_t)target->size) {
        set_err(http_code, err_buf, err_len, 400, "Firmware exceeds target OTA partition size");
        return false;
    }

    uint32_t chunk_sz = req_chunk ? req_chunk : RESCUE_OTA_DEFAULT_CHUNK;
    if (chunk_sz < RESCUE_OTA_MIN_CHUNK) {
        chunk_sz = RESCUE_OTA_MIN_CHUNK;
    } else if (chunk_sz > RESCUE_OTA_MAX_CHUNK) {
        chunk_sz = RESCUE_OTA_MAX_CHUNK;
    }

    char sha_lower[65];
    to_lower_hex64(sha256_hex, sha_lower);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const int64_t now_us = esp_timer_get_time();
    if (s_sess.active && !s_sess.busy &&
        (now_us - s_sess.last_activity_us) >= (int64_t)RESCUE_OTA_IDLE_TIMEOUT_MS * 1000LL) {
        reset_session_locked();
    }

    if (s_sess.busy) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 409, "OTA operation in progress");
        return false;
    }

    const bool same =
        s_sess.active &&
        s_sess.part == target &&
        s_sess.total_size == (size_t)total_size &&
        strcasecmp(s_sess.expected_sha256, sha_lower) == 0;

    if (same) {
        s_sess.chunk_size = chunk_sz;
        s_sess.last_activity_us = now_us;
        resp->resumed = true;
        resp->received = s_sess.received;
        resp->chunk_size = s_sess.chunk_size;
        copy_str(resp->slot, sizeof(resp->slot), s_sess.slot);
        ESP_LOGI(TAG, "Resumed OTA (%s): %u/%u B",
                 s_sess.slot, (unsigned)s_sess.received, (unsigned)s_sess.total_size);
    } else {
        reset_session_locked();
        s_sess.active = true;
        s_sess.part = target;
        copy_str(s_sess.slot, sizeof(s_sess.slot), slot_name_for_subtype(target_st));
        s_sess.total_size = (size_t)total_size;
        s_sess.received = 0;
        s_sess.erased_up_to = 0;
        s_sess.chunk_size = chunk_sz;
        copy_str(s_sess.expected_sha256, sizeof(s_sess.expected_sha256), sha_lower);
        s_sess.last_activity_us = now_us;
        resp->resumed = false;
        resp->received = 0;
        resp->chunk_size = chunk_sz;
        copy_str(resp->slot, sizeof(resp->slot), s_sess.slot);
        ESP_LOGI(TAG, "Started OTA (%s/%s): %u B, chunk=%u B",
                 s_sess.slot, target->label, (unsigned)s_sess.total_size, (unsigned)chunk_sz);
    }
    xSemaphoreGive(s_mtx);

    int pct = (resp->received > 0 && total_size > 0)
                  ? (int)((resp->received * 100ULL) / total_size)
                  : 0;
    char status[24];
    snprintf(status, sizeof(status), "FLASH: %d%%", pct);
    rescue_oled_set_status(status, pct);
    return true;
}

bool rescue_ota_write_chunk(size_t offset,
                            uint32_t expected_crc32,
                            const uint8_t *data,
                            size_t len,
                            rescue_ota_chunk_resp_t *resp,
                            int *http_code,
                            char *err_buf,
                            size_t err_len)
{
    if (!resp || !data || len == 0 || len > RESCUE_OTA_MAX_CHUNK) {
        set_err(http_code, err_buf, err_len, 400, "Invalid chunk size");
        return false;
    }
    memset(resp, 0, sizeof(*resp));

    const uint32_t actual_crc = esp_rom_crc32_le(0, data, (uint32_t)len);

    const esp_partition_t *target = NULL;
    bool need_erase = false;
    size_t erase_start = 0;
    size_t erase_end = 0;
    size_t write_end = 0;
    size_t total_size = 0;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_sess.active || !is_allowed_write_target(s_sess.part)) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 400, "No active OTA session");
        return false;
    }
    if (s_sess.busy) {
        resp->expected = s_sess.received;
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 409, "OTA busy");
        return false;
    }

    if (offset > s_sess.received) {
        resp->expected = s_sess.received;
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 409, "offset mismatch");
        return false;
    }

    if (actual_crc != expected_crc32) {
        resp->expected = s_sess.received;
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 400, "crc mismatch");
        return false;
    }

    if (offset < s_sess.received) {
        if (len <= s_sess.received - offset) {
            s_sess.last_activity_us = esp_timer_get_time();
            resp->duplicate = true;
            resp->received = s_sess.received;
            xSemaphoreGive(s_mtx);
            return true;
        }
        resp->expected = s_sess.received;
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 409, "offset mismatch");
        return false;
    }

    /* offset == s_sess.received */
    if (offset == 0) {
        const char *hdr_err = NULL;
        if (!validate_header_bytes(data, len, &hdr_err)) {
            reset_session_locked();
            xSemaphoreGive(s_mtx);
            rescue_oled_set_status("BAD FIRMWARE!", -1);
            set_err(http_code, err_buf, err_len, 400, hdr_err ? hdr_err : "Invalid firmware header");
            return false;
        }
    }

    if (offset > s_sess.total_size || len > s_sess.total_size - offset) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 400, "Chunk exceeds firmware size");
        return false;
    }

    write_end = offset + len;
    if (write_end > s_sess.erased_up_to) {
        erase_start = s_sess.erased_up_to;
        erase_end = (write_end + RESCUE_FLASH_SECTOR_SIZE - 1U) & ~(RESCUE_FLASH_SECTOR_SIZE - 1U);
        if (erase_end > s_sess.part->size) {
            reset_session_locked();
            xSemaphoreGive(s_mtx);
            set_err(http_code, err_buf, err_len, 400, "Erase exceeds partition size");
            return false;
        }
        need_erase = true;
    }

    target = s_sess.part;
    total_size = s_sess.total_size;
    s_sess.busy = true;
    xSemaphoreGive(s_mtx);

    /* Perform flash I/O outside mutex */
    esp_err_t erase_rc = ESP_OK;
    esp_err_t write_rc = ESP_OK;
    if (need_erase) {
        erase_rc = esp_partition_erase_range(target, erase_start, erase_end - erase_start);
    }
    if (erase_rc == ESP_OK) {
        write_rc = esp_partition_write(target, offset, data, len);
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_sess.busy = false;
    if (erase_rc != ESP_OK) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 500, "Flash erase failed");
        return false;
    }
    if (need_erase) {
        s_sess.erased_up_to = erase_end;
    }
    if (write_rc != ESP_OK) {
        reset_session_locked();
        xSemaphoreGive(s_mtx);
        rescue_oled_set_status("FLASH WRITE ERR", -1);
        set_err(http_code, err_buf, err_len, 500, "Flash write failed");
        return false;
    }
    s_sess.received = write_end;
    s_sess.last_activity_us = esp_timer_get_time();
    resp->received = s_sess.received;
    xSemaphoreGive(s_mtx);

    int pct = (total_size > 0) ? (int)(((uint64_t)write_end * 100ULL) / total_size) : 0;
    if (pct > 100) {
        pct = 100;
    }
    char status[24];
    snprintf(status, sizeof(status), "FLASH: %d%%", pct);
    rescue_oled_set_status(status, pct);
    return true;
}

bool rescue_ota_finish(char *slot_out,
                       size_t slot_out_len,
                       int *http_code,
                       char *err_buf,
                       size_t err_len)
{
    const esp_partition_t *target = NULL;
    size_t total_size = 0;
    char expected_sha[65];
    char slot_name[8];

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_sess.active || !is_allowed_write_target(s_sess.part)) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 400, "No active OTA session");
        return false;
    }
    if (s_sess.busy) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 409, "OTA operation in progress");
        return false;
    }
    if (s_sess.received != s_sess.total_size) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 400, "Upload incomplete");
        return false;
    }
    s_sess.busy = true;
    target = s_sess.part;
    total_size = s_sess.total_size;
    copy_str(expected_sha, sizeof(expected_sha), s_sess.expected_sha256);
    copy_str(slot_name, sizeof(slot_name), s_sess.slot);
    xSemaphoreGive(s_mtx);

    rescue_oled_set_status("VERIFY SHA256", 100);

    char actual_sha[65];
    bool ok = true;
    int err_code = 0;
    const char *err_msg = NULL;

    if (!compute_partition_sha256(target, total_size, actual_sha)) {
        ok = false;
        err_code = 500;
        err_msg = "Flash readback SHA-256 failed";
    } else if (strcasecmp(actual_sha, expected_sha) != 0) {
        ESP_LOGE(TAG, "SHA-256 mismatch: got=%.16s... exp=%.16s...", actual_sha, expected_sha);
        ok = false;
        err_code = 400;
        err_msg = "sha256 mismatch";
    } else if (!validate_partition_image(target, NULL, NULL, &err_msg)) {
        ESP_LOGE(TAG, "Image validation failed: %s", err_msg ? err_msg : "invalid");
        ok = false;
        err_code = 400;
    } else {
        esp_err_t rc = esp_ota_set_boot_partition(target);
        if (rc != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (%d)", (int)rc);
            ok = false;
            err_code = 500;
            err_msg = "Failed to set boot partition";
        }
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    reset_session_locked();
    xSemaphoreGive(s_mtx);

    if (!ok) {
        rescue_oled_set_status("VERIFY FAILED!", -1);
        set_err(http_code, err_buf, err_len, err_code, err_msg ? err_msg : "Verification failed");
        return false;
    }

    copy_str(slot_out, slot_out_len, slot_name);
    rescue_oled_set_status("DONE! REBOOT", 100);
    ESP_LOGI(TAG, "OTA verified OK (%s, %u B) -> rebooting", slot_name, (unsigned)total_size);
    return true;
}

bool rescue_ota_abort(int *http_code, char *err_buf, size_t err_len)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_sess.busy) {
        xSemaphoreGive(s_mtx);
        set_err(http_code, err_buf, err_len, 409, "OTA operation in progress");
        return false;
    }
    reset_session_locked();
    xSemaphoreGive(s_mtx);

    rescue_oled_set_status("READY", -1);
    ESP_LOGI(TAG, "OTA session aborted");
    return true;
}
