#include "rescue_dns.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "rescue_dns";

static size_t build_dns_response(const uint8_t *req, size_t req_len, uint8_t *resp, size_t resp_cap)
{
    /* RFC 1035 header is 12 bytes */
    if (req_len < 12 || resp_cap < 64) {
        return 0;
    }
    /* Only answer standard queries (QR=0, OPCODE=0) with at least 1 question */
    if ((req[2] & 0xF8U) != 0x00U) {
        return 0;
    }
    const uint16_t qdcount = (uint16_t)(((uint16_t)req[4] << 8) | req[5]);
    if (qdcount == 0) {
        return 0;
    }

    /* Walk QNAME labels strictly within bounds */
    size_t pos = 12;
    while (pos < req_len) {
        const uint8_t label_len = req[pos];
        if (label_len == 0) {
            pos += 1;
            break;
        }
        /* Reject compression pointers or oversized labels in question */
        if ((label_len & 0xC0U) != 0 || label_len > 63) {
            return 0;
        }
        if (pos + 1 + label_len >= req_len) {
            return 0;
        }
        pos += 1 + label_len;
    }
    /* Question tail: QTYPE (2B) + QCLASS (2B) */
    if (pos + 4 > req_len) {
        return 0;
    }
    const uint16_t qtype = (uint16_t)(((uint16_t)req[pos] << 8) | req[pos + 1]);
    const bool want_a = (qtype == 1U || qtype == 255U); /* Type A or ANY */
    const size_t q_end = pos + 4;
    const size_t need = want_a ? (q_end + 16U) : q_end;
    if (need > resp_cap) {
        return 0;
    }

    /* Copy header + first question verbatim */
    memcpy(resp, req, q_end);

    /* Flags: QR=1, AA=1, RD copied, RA=1, RCODE=0 (NOERROR) */
    resp[2] = (uint8_t)(0x84U | (req[2] & 0x01U));
    resp[3] = 0x80U;
    /* QDCOUNT=1, ANCOUNT=1 (for A/ANY) or 0 (for AAAA/HTTPS/other), NSCOUNT=0, ARCOUNT=0 */
    resp[4] = 0x00; resp[5] = 0x01;
    resp[6] = 0x00; resp[7] = want_a ? 0x01U : 0x00U;
    resp[8] = 0x00; resp[9] = 0x00;
    resp[10] = 0x00; resp[11] = 0x00;

    if (!want_a) {
        return q_end;
    }

    /* Answer RR: pointer to offset 12 (0xC00C), Type A, Class IN, TTL 60s, 192.168.4.1 */
    static const uint8_t answer[16] = {
        0xC0, 0x0C,             /* Name pointer -> question QNAME */
        0x00, 0x01,             /* Type A */
        0x00, 0x01,             /* Class IN */
        0x00, 0x00, 0x00, 0x3C, /* TTL = 60s */
        0x00, 0x04,             /* RDLENGTH = 4 */
        192, 168, 4, 1          /* 192.168.4.1 */
    };
    memcpy(&resp[q_end], answer, sizeof(answer));
    return q_end + sizeof(answer);
}

static void dns_server_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create UDP socket");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(53);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind UDP port 53");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Captive Portal DNS listening on UDP/53 -> 192.168.4.1");

    static uint8_t rx_buf[512];
    static uint8_t tx_buf[512];
    for (;;) {
        struct sockaddr_in src_addr;
        socklen_t src_len = sizeof(src_addr);
        ssize_t n = recvfrom(sock, rx_buf, sizeof(rx_buf), 0,
                             (struct sockaddr *)&src_addr, &src_len);
        if (n <= 0) {
            continue;
        }
        size_t resp_len = build_dns_response(rx_buf, (size_t)n, tx_buf, sizeof(tx_buf));
        if (resp_len > 0) {
            (void)sendto(sock, tx_buf, resp_len, 0,
                         (const struct sockaddr *)&src_addr, src_len);
        }
    }
}

void rescue_dns_start(void)
{
    xTaskCreate(dns_server_task, "rescue_dns", 3072, NULL, 3, NULL);
}
