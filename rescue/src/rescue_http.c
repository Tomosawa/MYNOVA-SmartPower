#include "rescue_http.h"
#include "rescue_config.h"
#include "rescue_oled.h"
#include "rescue_ota.h"
#include "rescue_web_asset.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "nvs_flash.h"

static const char *TAG = "rescue_http";

static rescue_reboot_cb_t s_reboot_cb = NULL;
static uint8_t            s_chunk_buf[RESCUE_OTA_MAX_CHUNK];

static const char *http_status_str(int code)
{
    switch (code) {
        case 200: return "200 OK";
        case 400: return "400 Bad Request";
        case 403: return "403 Forbidden";
        case 404: return "404 Not Found";
        case 409: return "409 Conflict";
        case 413: return "413 Content Too Large";
        default:  return "500 Internal Server Error";
    }
}

static void json_append_raw(char *dst, size_t cap, size_t *pos, const char *s)
{
    if (!dst || !pos || !s || *pos >= cap) {
        return;
    }
    while (*s != '\0' && *pos + 1 < cap) {
        dst[(*pos)++] = *s++;
    }
    dst[*pos] = '\0';
}

static void json_append_escaped(char *dst, size_t cap, size_t *pos, const char *s)
{
    json_append_raw(dst, cap, pos, "\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
            if (*p == '"' || *p == '\\') {
                char esc[3] = {'\\', (char)*p, '\0'};
                json_append_raw(dst, cap, pos, esc);
            } else if (*p < 0x20U) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)*p);
                json_append_raw(dst, cap, pos, esc);
            } else {
                char ch[2] = {(char)*p, '\0'};
                json_append_raw(dst, cap, pos, ch);
            }
        }
    }
    json_append_raw(dst, cap, pos, "\"");
}

/* Locate a top-level JSON key (skipping string values) and return pointer to value start. */
static const char *json_find_value(const char *json, const char *key)
{
    if (!json || !key) {
        return NULL;
    }
    const size_t klen = strlen(key);
    const char *p = json;
    int depth = 0;

    while (*p != '\0') {
        while (*p != '\0' && isspace((unsigned char)*p)) {
            ++p;
        }
        if (*p == '{') {
            ++depth;
            ++p;
            continue;
        }
        if (*p == '}') {
            if (depth > 0) {
                --depth;
            }
            ++p;
            continue;
        }
        if (*p == '"') {
            const char *kstart = p + 1;
            ++p;
            while (*p != '\0' && *p != '"') {
                if (*p == '\\' && p[1] != '\0') {
                    p += 2;
                } else {
                    ++p;
                }
            }
            if (*p != '"') {
                return NULL;
            }
            const size_t slen = (size_t)(p - kstart);
            ++p; /* skip closing quote */

            while (*p != '\0' && isspace((unsigned char)*p)) {
                ++p;
            }
            if (*p == ':') {
                ++p;
                while (*p != '\0' && isspace((unsigned char)*p)) {
                    ++p;
                }
                if (depth == 1 && slen == klen && memcmp(kstart, key, klen) == 0) {
                    return p;
                }
            }
            continue;
        }
        ++p;
    }
    return NULL;
}

static bool json_get_string(const char *json, const char *key, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    const char *v = json_find_value(json, key);
    if (!v || *v != '"') {
        return false;
    }
    ++v;
    size_t n = 0;
    while (*v != '\0' && *v != '"') {
        char c = *v++;
        if (c == '\\') {
            if (*v == '\0') {
                return false;
            }
            c = *v++;
        }
        if (n + 1 >= cap) {
            return false;
        }
        out[n++] = c;
    }
    if (*v != '"') {
        return false;
    }
    out[n] = '\0';
    return true;
}

static bool json_get_u64(const char *json, const char *key, uint64_t *out)
{
    if (!out) {
        return false;
    }
    const char *v = json_find_value(json, key);
    if (!v || !isdigit((unsigned char)*v)) {
        return false;
    }
    uint64_t acc = 0;
    while (isdigit((unsigned char)*v)) {
        uint64_t d = (uint64_t)(*v - '0');
        if (acc > (UINT64_MAX - d) / 10ULL) {
            return false;
        }
        acc = acc * 10ULL + d;
        ++v;
    }
    if (*v != '\0' && *v != ',' && *v != '}' && !isspace((unsigned char)*v)) {
        return false;
    }
    *out = acc;
    return true;
}

static bool parse_dec_size(const char *s, size_t *out)
{
    if (!s || !out || !isdigit((unsigned char)s[0])) {
        return false;
    }
    uint64_t acc = 0;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
        uint64_t d = (uint64_t)(s[i] - '0');
        if (acc > ((uint64_t)SIZE_MAX - d) / 10ULL) {
            return false;
        }
        acc = acc * 10ULL + d;
    }
    *out = (size_t)acc;
    return true;
}

static bool parse_hex_u32(const char *s, uint32_t *out)
{
    if (!s || !out || s[0] == '\0') {
        return false;
    }
    uint32_t acc = 0;
    size_t len = 0;
    while (s[len] != '\0') {
        if (len >= 8) {
            return false;
        }
        unsigned char c = (unsigned char)s[len];
        uint32_t v = 0;
        if (c >= '0' && c <= '9') {
            v = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v = (uint32_t)(10 + c - 'a');
        } else if (c >= 'A' && c <= 'F') {
            v = (uint32_t)(10 + c - 'A');
        } else {
            return false;
        }
        acc = (acc << 4) | v;
        ++len;
    }
    *out = acc;
    return len > 0;
}

static esp_err_t send_json(httpd_req_t *req, int code, const char *body, bool close_conn)
{
    httpd_resp_set_status(req, http_status_str(code));
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (close_conn) {
        httpd_resp_set_hdr(req, "Connection", "close");
    }
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_error(httpd_req_t *req, int code, const char *msg)
{
    char buf[256];
    size_t pos = 0;
    buf[0] = '\0';
    json_append_raw(buf, sizeof(buf), &pos, "{\"ok\":false,\"error\":");
    json_append_escaped(buf, sizeof(buf), &pos, msg ? msg : "Error");
    json_append_raw(buf, sizeof(buf), &pos, "}");
    return send_json(req, code, buf, false);
}

static esp_err_t send_error_expected(httpd_req_t *req, int code, const char *msg, size_t expected)
{
    char buf[280];
    size_t pos = 0;
    buf[0] = '\0';
    json_append_raw(buf, sizeof(buf), &pos, "{\"ok\":false,\"error\":");
    json_append_escaped(buf, sizeof(buf), &pos, msg ? msg : "Error");
    char tail[48];
    snprintf(tail, sizeof(tail), ",\"expected\":%u}", (unsigned)expected);
    json_append_raw(buf, sizeof(buf), &pos, tail);
    return send_json(req, code, buf, false);
}

static bool read_small_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len >= cap) {
        return false;
    }
    size_t remaining = req->content_len;
    size_t got = 0;
    int timeouts = 0;
    while (remaining > 0) {
        int r = httpd_req_recv(req, buf + got, remaining);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 3) {
                return false;
            }
            continue;
        }
        if (r <= 0) {
            return false;
        }
        got += (size_t)r;
        remaining -= (size_t)r;
    }
    buf[got] = '\0';
    return true;
}

static void drain_body(httpd_req_t *req)
{
    char tmp[64];
    size_t remaining = req->content_len;
    while (remaining > 0) {
        size_t want = remaining > sizeof(tmp) ? sizeof(tmp) : remaining;
        int r = httpd_req_recv(req, tmp, want);
        if (r <= 0) {
            break;
        }
        remaining -= (size_t)r;
    }
}

/* --------------------------------------------------------------------------
 * HTTP Route Handlers
 * -------------------------------------------------------------------------- */

static esp_err_t handle_index(httpd_req_t *req)
{
    rescue_oled_wake();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    return httpd_resp_send(req, (const char *)RESCUE_WEB_HTML_GZ, (ssize_t)RESCUE_WEB_HTML_GZ_LEN);
}

static void append_slot_json(char *buf, size_t cap, size_t *pos, const rescue_slot_info_t *s)
{
    char num[96];
    json_append_raw(buf, cap, pos, "{\"slot\":");
    json_append_escaped(buf, cap, pos, s->slot);
    json_append_raw(buf, cap, pos, ",\"label\":");
    json_append_escaped(buf, cap, pos, s->label[0] ? s->label : s->slot);
    snprintf(num, sizeof(num), ",\"present\":%s,\"valid\":%s,\"partSize\":%" PRIu32 ",\"imageSize\":%" PRIu32,
             s->present ? "true" : "false",
             s->valid ? "true" : "false",
             s->part_size,
             s->image_size);
    json_append_raw(buf, cap, pos, num);
    json_append_raw(buf, cap, pos, ",\"version\":");
    json_append_escaped(buf, cap, pos, s->version);
    json_append_raw(buf, cap, pos, ",\"project\":");
    json_append_escaped(buf, cap, pos, s->project);
    json_append_raw(buf, cap, pos, ",\"date\":");
    json_append_escaped(buf, cap, pos, s->date);
    json_append_raw(buf, cap, pos, ",\"time\":");
    json_append_escaped(buf, cap, pos, s->time);
    json_append_raw(buf, cap, pos, ",\"state\":");
    json_append_escaped(buf, cap, pos, s->state);
    json_append_raw(buf, cap, pos, "}");
}

static esp_err_t handle_info(httpd_req_t *req)
{
    rescue_oled_wake();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const uint32_t flash_bytes = rescue_ota_flash_size_bytes();
    const uint32_t uptime_sec = (uint32_t)(esp_timer_get_time() / 1000000LL);

    rescue_slot_info_t s0, s1;
    rescue_ota_inspect_slot(ESP_PARTITION_SUBTYPE_APP_OTA_0, &s0);
    rescue_ota_inspect_slot(ESP_PARTITION_SUBTYPE_APP_OTA_1, &s1);

    char buf[1400];
    size_t pos = 0;
    buf[0] = '\0';

    json_append_raw(buf, sizeof(buf), &pos, "{\"running\":");
    json_append_escaped(buf, sizeof(buf), &pos, running ? running->label : "factory");
    json_append_raw(buf, sizeof(buf), &pos, ",\"rescueVersion\":");
    json_append_escaped(buf, sizeof(buf), &pos, app_desc ? app_desc->version : "2.2.0-rescue");
    char head[192];
    snprintf(head, sizeof(head),
             ",\"flashMB\":%" PRIu32 ",\"flashBytes\":%" PRIu32
             ",\"apSsid\":\"%s\",\"ip\":\"%s\",\"psuLockedOff\":true,\"uptimeSec\":%" PRIu32 ",\"slots\":[",
             flash_bytes / (1024U * 1024U), flash_bytes,
             RESCUE_AP_SSID, RESCUE_AP_IP_STR, uptime_sec);
    json_append_raw(buf, sizeof(buf), &pos, head);
    append_slot_json(buf, sizeof(buf), &pos, &s0);
    json_append_raw(buf, sizeof(buf), &pos, ",");
    append_slot_json(buf, sizeof(buf), &pos, &s1);
    json_append_raw(buf, sizeof(buf), &pos, "]}");

    return send_json(req, 200, buf, false);
}

static esp_err_t handle_ota_status(httpd_req_t *req)
{
    rescue_oled_wake();
    rescue_ota_status_t st;
    rescue_ota_get_status(&st);

    char buf[280];
    size_t pos = 0;
    buf[0] = '\0';
    char head[160];
    snprintf(head, sizeof(head),
             "{\"active\":%s,\"size\":%u,\"received\":%u,\"chunkSize\":%" PRIu32 ",\"slot\":",
             st.active ? "true" : "false",
             (unsigned)st.total_size,
             (unsigned)st.received,
             st.chunk_size);
    json_append_raw(buf, sizeof(buf), &pos, head);
    json_append_escaped(buf, sizeof(buf), &pos, st.slot);
    json_append_raw(buf, sizeof(buf), &pos, ",\"sha256\":");
    json_append_escaped(buf, sizeof(buf), &pos, st.sha256);
    json_append_raw(buf, sizeof(buf), &pos, "}");
    return send_json(req, 200, buf, false);
}

static esp_err_t handle_ota_begin(httpd_req_t *req)
{
    rescue_oled_wake();
    char body[512];
    if (!read_small_body(req, body, sizeof(body))) {
        return send_error(req, 400, "Invalid or oversized JSON body");
    }

    uint64_t total_size = 0;
    char sha256[72];
    if (!json_get_u64(body, "size", &total_size) ||
        !json_get_string(body, "sha256", sha256, sizeof(sha256))) {
        return send_error(req, 400, "Missing size or sha256");
    }

    uint64_t req_chunk_u64 = RESCUE_OTA_DEFAULT_CHUNK;
    (void)json_get_u64(body, "chunkSize", &req_chunk_u64);
    uint32_t req_chunk = (req_chunk_u64 > RESCUE_OTA_MAX_CHUNK)
                             ? RESCUE_OTA_MAX_CHUNK
                             : (uint32_t)req_chunk_u64;

    char slot[16] = "auto";
    (void)json_get_string(body, "slot", slot, sizeof(slot));

    rescue_ota_begin_resp_t resp;
    int code = 200;
    char err[128] = "";
    if (!rescue_ota_begin(slot, total_size, sha256, req_chunk, &resp, &code, err, sizeof(err))) {
        return send_error(req, code, err);
    }

    char out[200];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"resumed\":%s,\"slot\":\"%s\",\"received\":%u,\"chunkSize\":%" PRIu32 "}",
             resp.resumed ? "true" : "false",
             resp.slot,
             (unsigned)resp.received,
             resp.chunk_size);
    return send_json(req, 200, out, false);
}

static esp_err_t handle_ota_chunk(httpd_req_t *req)
{
    rescue_oled_wake();

    if (req->content_len == 0) {
        return send_error(req, 400, "Empty chunk body");
    }
    if (req->content_len > RESCUE_OTA_MAX_CHUNK) {
        drain_body(req);
        return send_error(req, 413, "Chunk too large (max 16384 bytes)");
    }

    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        drain_body(req);
        return send_error(req, 400, "Missing offset or crc32 query parameters");
    }

    char off_str[24];
    char crc_str[16];
    if (httpd_query_key_value(query, "offset", off_str, sizeof(off_str)) != ESP_OK ||
        httpd_query_key_value(query, "crc32", crc_str, sizeof(crc_str)) != ESP_OK) {
        drain_body(req);
        return send_error(req, 400, "Missing offset or crc32");
    }

    size_t offset = 0;
    uint32_t expected_crc = 0;
    if (!parse_dec_size(off_str, &offset) || !parse_hex_u32(crc_str, &expected_crc)) {
        drain_body(req);
        return send_error(req, 400, "Invalid offset or crc32");
    }

    size_t got = 0;
    size_t want = req->content_len;
    int timeouts = 0;
    while (got < want) {
        int r = httpd_req_recv(req, (char *)(s_chunk_buf + got), want - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 3) {
                return ESP_FAIL;
            }
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += (size_t)r;
    }

    rescue_ota_chunk_resp_t resp;
    int code = 200;
    char err[128] = "";
    if (!rescue_ota_write_chunk(offset, expected_crc, s_chunk_buf, got, &resp, &code, err, sizeof(err))) {
        if (code == 409 || strcmp(err, "crc mismatch") == 0) {
            return send_error_expected(req, code, err, resp.expected);
        }
        return send_error(req, code, err);
    }

    char out[128];
    if (resp.duplicate) {
        snprintf(out, sizeof(out), "{\"ok\":true,\"received\":%u,\"duplicate\":true}",
                 (unsigned)resp.received);
    } else {
        snprintf(out, sizeof(out), "{\"ok\":true,\"received\":%u}", (unsigned)resp.received);
    }
    return send_json(req, 200, out, false);
}

static esp_err_t handle_ota_finish(httpd_req_t *req)
{
    rescue_oled_wake();
    drain_body(req);

    char slot[16] = "";
    int code = 200;
    char err[128] = "";
    if (!rescue_ota_finish(slot, sizeof(slot), &code, err, sizeof(err))) {
        return send_error(req, code, err);
    }

    char out[128];
    snprintf(out, sizeof(out), "{\"ok\":true,\"rebooting\":true,\"slot\":\"%s\"}", slot);
    esp_err_t rc = send_json(req, 200, out, true);
    if (s_reboot_cb) {
        s_reboot_cb();
    }
    return rc;
}

static esp_err_t handle_ota_abort(httpd_req_t *req)
{
    rescue_oled_wake();
    drain_body(req);

    int code = 200;
    char err[128] = "";
    if (!rescue_ota_abort(&code, err, sizeof(err))) {
        return send_error(req, code, err);
    }
    return send_json(req, 200, "{\"ok\":true}", false);
}

static esp_err_t handle_boot(httpd_req_t *req)
{
    rescue_oled_wake();
    char body[256];
    if (!read_small_body(req, body, sizeof(body))) {
        return send_error(req, 400, "Invalid JSON body");
    }

    char slot[16];
    if (!json_get_string(body, "slot", slot, sizeof(slot))) {
        return send_error(req, 400, "Missing slot");
    }

    int code = 200;
    char err[128] = "";
    if (!rescue_ota_boot_slot(slot, &code, err, sizeof(err))) {
        return send_error(req, code, err);
    }

    char oled_msg[24];
    snprintf(oled_msg, sizeof(oled_msg), "BOOT: %s", slot);
    rescue_oled_set_status(oled_msg, -1);

    char out[128];
    snprintf(out, sizeof(out), "{\"ok\":true,\"rebooting\":true,\"slot\":\"%s\"}", slot);
    esp_err_t rc = send_json(req, 200, out, true);
    if (s_reboot_cb) {
        s_reboot_cb();
    }
    return rc;
}

static esp_err_t handle_nvs_clear(httpd_req_t *req)
{
    rescue_oled_wake();
    char body[256];
    if (!read_small_body(req, body, sizeof(body))) {
        return send_error(req, 400, "Invalid JSON body");
    }

    char confirm[32];
    if (!json_get_string(body, "confirm", confirm, sizeof(confirm)) ||
        strcmp(confirm, "CLEAR_NVS") != 0) {
        return send_error(req, 400, "Confirmation required ({\"confirm\":\"CLEAR_NVS\"})");
    }

    (void)nvs_flash_deinit();
    esp_err_t rc = nvs_flash_erase();
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(rc));
        return send_error(req, 500, "Failed to erase NVS partition");
    }

    ESP_LOGW(TAG, "NVS partition erased on user request");
    rescue_oled_set_status("NVS CLEARED", -1);
    esp_err_t send_rc = send_json(req, 200, "{\"ok\":true,\"rebooting\":true}", true);
    if (s_reboot_cb) {
        s_reboot_cb();
    }
    return send_rc;
}

static esp_err_t handle_reboot(httpd_req_t *req)
{
    rescue_oled_wake();
    drain_body(req);
    rescue_oled_set_status("REBOOTING...", -1);
    esp_err_t rc = send_json(req, 200, "{\"ok\":true,\"rebooting\":true}", true);
    if (s_reboot_cb) {
        s_reboot_cb();
    }
    return rc;
}

static esp_err_t handle_404_captive(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    rescue_oled_wake();
    if (strncmp(req->uri, "/api/", 5) == 0 || strcmp(req->uri, "/api") == 0) {
        return send_error(req, 404, "API endpoint not found");
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" RESCUE_AP_IP_STR "/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

void rescue_http_start(rescue_reboot_cb_t on_reboot_request)
{
    s_reboot_cb = on_reboot_request;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 12;
    cfg.max_open_sockets = 6;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    cfg.stack_size = 8192;

    httpd_handle_t server = NULL;
    esp_err_t rc = httpd_start(&server, &cfg);
    if (rc != ESP_OK || !server) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(rc));
        return;
    }

    static const httpd_uri_t routes[] = {
        { .uri = "/",               .method = HTTP_GET,  .handler = handle_index,      .user_ctx = NULL },
        { .uri = "/api/info",       .method = HTTP_GET,  .handler = handle_info,       .user_ctx = NULL },
        { .uri = "/api/ota/status", .method = HTTP_GET,  .handler = handle_ota_status, .user_ctx = NULL },
        { .uri = "/api/ota/begin",  .method = HTTP_POST, .handler = handle_ota_begin,  .user_ctx = NULL },
        { .uri = "/api/ota/chunk",  .method = HTTP_POST, .handler = handle_ota_chunk,  .user_ctx = NULL },
        { .uri = "/api/ota/finish", .method = HTTP_POST, .handler = handle_ota_finish, .user_ctx = NULL },
        { .uri = "/api/ota/abort",  .method = HTTP_POST, .handler = handle_ota_abort,  .user_ctx = NULL },
        { .uri = "/api/boot",       .method = HTTP_POST, .handler = handle_boot,       .user_ctx = NULL },
        { .uri = "/api/nvs/clear",  .method = HTTP_POST, .handler = handle_nvs_clear,  .user_ctx = NULL },
        { .uri = "/api/reboot",     .method = HTTP_POST, .handler = handle_reboot,     .user_ctx = NULL },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        httpd_register_uri_handler(server, &routes[i]);
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, handle_404_captive);

    ESP_LOGI(TAG, "Rescue HTTP server started on http://%s/ (UI gzip=%u B)",
             RESCUE_AP_IP_STR, (unsigned)RESCUE_WEB_HTML_GZ_LEN);
}
