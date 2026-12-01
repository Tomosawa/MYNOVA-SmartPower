#pragma once

typedef void (*rescue_reboot_cb_t)(void);

/**
 * Start embedded HTTP server on port 80 serving the bilingual Rescue UI,
 * Captive Portal 302 redirect, and JSON API endpoints.
 */
void rescue_http_start(rescue_reboot_cb_t on_reboot_request);
