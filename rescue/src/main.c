#include "rescue_config.h"
#include "rescue_dns.h"
#include "rescue_http.h"
#include "rescue_oled.h"
#include "rescue_ota.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "nvs_flash.h"

static const char *TAG = "mynova_rescue";

static _Atomic bool s_reboot_req = false;

static void schedule_delayed_reboot(void)
{
    atomic_store(&s_reboot_req, true);
}

static void init_psu_safety_lock_off(void)
{
    /* HARDWARE SAFETY FIRST: 12V server PSU output MUST stay HARD-LOCKED OFF in Rescue mode! */
    gpio_set_level(RESCUE_PIN_SW_PSON, 0);
    gpio_set_level(RESCUE_PIN_SW_PSKILL, 0);

    const gpio_config_t safe_cfg = {
        .pin_bit_mask = (1ULL << RESCUE_PIN_SW_PSON) | (1ULL << RESCUE_PIN_SW_PSKILL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&safe_cfg);

    gpio_set_level(RESCUE_PIN_SW_PSON, 0);
    gpio_set_level(RESCUE_PIN_SW_PSKILL, 0);
}

static void init_buttons(void)
{
    const gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << RESCUE_PIN_BTN_L) | (1ULL << RESCUE_PIN_BTN_R),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);
}

static void init_softap(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    if (ap_netif) {
        esp_netif_ip_info_t ip_info;
        memset(&ip_info, 0, sizeof(ip_info));
        IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
        IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
        IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
        (void)esp_netif_dhcps_stop(ap_netif);
        (void)esp_netif_set_ip_info(ap_netif, &ip_info);
        (void)esp_netif_dhcps_start(ap_netif);
    }

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    /* Never depend on NVS for WiFi so Rescue SoftAP boots even if NVS is corrupt */
    wifi_cfg.nvs_enable = 0;
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strncpy((char *)ap_cfg.ap.ssid, RESCUE_AP_SSID, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(RESCUE_AP_SSID);
    strncpy((char *)ap_cfg.ap.password, RESCUE_AP_PASS, sizeof(ap_cfg.ap.password) - 1);
    ap_cfg.ap.channel = RESCUE_AP_CHANNEL;
    ap_cfg.ap.max_connection = RESCUE_AP_MAX_CONN;
    ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_cfg.ap.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    (void)esp_wifi_set_max_tx_power(RESCUE_WIFI_TX_POWER_QDBM);

    ESP_LOGI(TAG, "SoftAP active: SSID=%s IP=%s CH=%d TX=20dBm PS=NONE",
             RESCUE_AP_SSID, RESCUE_AP_IP_STR, RESCUE_AP_CHANNEL);
}

void app_main(void)
{
    /* 1. HARDWARE SAFETY FIRST: hard-lock 12V PSU OFF before anything else */
    init_psu_safety_lock_off();

    /* 2. Front-panel buttons (GPIO4 Left SET, GPIO5 Right >) */
    init_buttons();

    /* 3. Minimal raw I2C0 SSD1306 OLED */
    rescue_oled_init();

    /* 4. Probe NVS without ever auto-erasing user WiFi/settings/kWh */
    esp_err_t nvs_rc = nvs_flash_init();
    if (nvs_rc != ESP_OK) {
        ESP_LOGW(TAG, "NVS init status=%s (preserved untouched; clear manually via Web UI if needed)",
                 esp_err_to_name(nvs_rc));
    }

    /* 5. OTA engine + SoftAP + Captive Portal DNS + HTTP server */
    rescue_ota_init();
    init_softap();
    rescue_dns_start();
    rescue_http_start(schedule_delayed_reboot);

    rescue_oled_set_status("READY", -1);
    ESP_LOGI(TAG, "MYNOVA Immortal Rescue ready");

    /* 6. Main monitor loop: physical Right button 3s hold + OLED power save + delayed reboot */
    bool prev_r = (gpio_get_level(RESCUE_PIN_BTN_R) == 0);
    bool prev_l = (gpio_get_level(RESCUE_PIN_BTN_L) == 0);
    bool r_armed = !prev_r; /* require release once if held during power-on */
    bool r_triggered = false;
    int64_t r_press_us = 0;
    bool reboot_pending = false;
    int64_t reboot_deadline_us = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));

        /* Defensive safety re-assertion */
        gpio_set_level(RESCUE_PIN_SW_PSON, 0);
        gpio_set_level(RESCUE_PIN_SW_PSKILL, 0);

        const int64_t now_us = esp_timer_get_time();
        if (!reboot_pending && atomic_load(&s_reboot_req)) {
            reboot_pending = true;
            reboot_deadline_us = now_us + ((int64_t)RESCUE_REBOOT_DELAY_MS * 1000LL);
        }
        if (reboot_pending && now_us >= reboot_deadline_us) {
            ESP_LOGI(TAG, "Executing scheduled reboot...");
            esp_restart();
        }

        const bool cur_l = (gpio_get_level(RESCUE_PIN_BTN_L) == 0);
        const bool cur_r = (gpio_get_level(RESCUE_PIN_BTN_R) == 0);

        if ((cur_l && !prev_l) || (cur_r && !prev_r)) {
            rescue_oled_wake();
        }

        if (!cur_r) {
            r_armed = true;
            if (prev_r) {
                r_triggered = false;
                rescue_oled_set_footer("Hold > 3s: Boot App");
            }
        } else if (r_armed && !r_triggered) {
            if (!prev_r) {
                r_press_us = now_us;
            }
            const int64_t held_ms = (now_us - r_press_us) / 1000LL;
            if (held_ms >= (int64_t)RESCUE_BTN_BOOT_HOLD_MS) {
                r_triggered = true;
                char slot[16] = "";
                const esp_partition_t *app = rescue_ota_find_bootable_app(slot, sizeof(slot));
                if (app && esp_ota_set_boot_partition(app) == ESP_OK) {
                    char msg[24];
                    snprintf(msg, sizeof(msg), "BOOT: %s", app->label);
                    rescue_oled_set_status(msg, -1);
                    rescue_oled_set_footer("Rebooting to App...");
                    ESP_LOGI(TAG, "Right button 3s hold -> booting %s (%s)", app->label, slot);
                    vTaskDelay(pdMS_TO_TICKS(800));
                    esp_restart();
                } else {
                    rescue_oled_set_status("NO VALID APP!", -1);
                    rescue_oled_set_footer("Flash *_ota.bin!");
                    ESP_LOGW(TAG, "Right button 3s hold: no valid app found in ota_0/ota_1");
                }
            } else if (held_ms >= 400) {
                int rem_s = (int)(((int64_t)RESCUE_BTN_BOOT_HOLD_MS - held_ms + 999LL) / 1000LL);
                if (rem_s < 1) {
                    rem_s = 1;
                }
                char hint[24];
                snprintf(hint, sizeof(hint), "Boot App in %ds...", rem_s);
                rescue_oled_set_footer(hint);
            }
        }

        prev_l = cur_l;
        prev_r = cur_r;

        rescue_oled_tick();
    }
}
