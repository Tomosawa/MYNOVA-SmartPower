#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_partition.h"

typedef struct {
    char     slot[8];       /* "ota_0" or "ota_1" */
    char     label[17];     /* "app0" or "app1" */
    bool     present;
    bool     valid;
    uint32_t part_size;
    uint32_t image_size;
    char     version[33];
    char     project[33];
    char     date[17];
    char     time[17];
    char     state[20];
} rescue_slot_info_t;

typedef struct {
    bool     active;
    char     slot[8];
    size_t   total_size;
    size_t   received;
    uint32_t chunk_size;
    char     sha256[65];
} rescue_ota_status_t;

typedef struct {
    bool     resumed;
    char     slot[8];
    size_t   received;
    uint32_t chunk_size;
} rescue_ota_begin_resp_t;

typedef struct {
    bool   duplicate;
    size_t received;
    size_t expected;
} rescue_ota_chunk_resp_t;

void     rescue_ota_init(void);
uint32_t rescue_ota_flash_size_bytes(void);

bool     rescue_ota_inspect_slot(esp_partition_subtype_t subtype, rescue_slot_info_t *out);
const esp_partition_t *rescue_ota_find_bootable_app(char *slot_out, size_t slot_out_len);
bool     rescue_ota_boot_slot(const char *slot_name, int *http_code, char *err_buf, size_t err_len);

void     rescue_ota_get_status(rescue_ota_status_t *out);
bool     rescue_ota_begin(const char *slot_req,
                          uint64_t total_size,
                          const char *sha256_hex,
                          uint32_t req_chunk,
                          rescue_ota_begin_resp_t *resp,
                          int *http_code,
                          char *err_buf,
                          size_t err_len);

bool     rescue_ota_write_chunk(size_t offset,
                                uint32_t expected_crc32,
                                const uint8_t *data,
                                size_t len,
                                rescue_ota_chunk_resp_t *resp,
                                int *http_code,
                                char *err_buf,
                                size_t err_len);

bool     rescue_ota_finish(char *slot_out,
                           size_t slot_out_len,
                           int *http_code,
                           char *err_buf,
                           size_t err_len);

bool     rescue_ota_abort(int *http_code, char *err_buf, size_t err_len);
