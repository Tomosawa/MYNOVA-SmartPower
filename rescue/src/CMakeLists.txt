idf_component_register(
    SRCS
        "main.c"
        "rescue_oled.c"
        "rescue_dns.c"
        "rescue_ota.c"
        "rescue_http.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        app_update
        bootloader_support
        driver
        esp_app_format
        esp_event
        esp_http_server
        esp_netif
        esp_partition
        esp_system
        esp_timer
        esp_wifi
        lwip
        mbedtls
        nvs_flash
        spi_flash
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
