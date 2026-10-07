#include "dns_server.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "dns";

#define DNS_PORT      53
#define DNS_MAX_LEN   512
#define DNS_HDR_LEN   12
#define QTYPE_A       1
#define QCLASS_IN     1

static uint32_t          s_ap_ip;
static volatile uint32_t s_queries;

uint32_t dns_server_queries(void)
{
    return s_queries;
}

// Builds the response in place. Returns the response length, 0 to drop the packet.
static int build_response(uint8_t *buf, int len)
{
    if (len < DNS_HDR_LEN) {
        return 0;
    }
    uint16_t flags = (uint16_t)(buf[2] << 8 | buf[3]);
    uint16_t qdcount = (uint16_t)(buf[4] << 8 | buf[5]);
    if ((flags & 0x8000) || qdcount != 1) {   // only plain queries with one question
        return 0;
    }
    // Walk the QNAME (labels only, no compression in questions).
    int pos = DNS_HDR_LEN;
    while (pos < len && buf[pos] != 0) {
        if (buf[pos] & 0xC0) {
            return 0;
        }
        pos += buf[pos] + 1;
    }
    pos += 1;                                  // terminating zero
    if (pos + 4 > len) {
        return 0;
    }
    uint16_t qtype = (uint16_t)(buf[pos] << 8 | buf[pos + 1]);
    uint16_t qclass = (uint16_t)(buf[pos + 2] << 8 | buf[pos + 3]);
    int qend = pos + 4;

    // Header: response, opcode copied, authoritative, recursion available, NOERROR.
    buf[2] = (uint8_t)(0x84 | (buf[2] & 0x79));   // QR=1, AA=1, keep opcode + RD
    buf[3] = 0x80;                                   // RA=1, RCODE=0
    buf[6] = 0; buf[7] = 0;                          // ANCOUNT
    buf[8] = 0; buf[9] = 0;                          // NSCOUNT
    buf[10] = 0; buf[11] = 0;                        // ARCOUNT (drop EDNS)

    if (qtype != QTYPE_A || qclass != QCLASS_IN) {
        return qend;                                 // empty answer: "no such record type"
    }
    if (qend + 16 > DNS_MAX_LEN) {
        return 0;
    }
    uint8_t *a = buf + qend;
    a[0] = 0xC0; a[1] = DNS_HDR_LEN;                 // pointer to QNAME
    a[2] = 0; a[3] = QTYPE_A;
    a[4] = 0; a[5] = QCLASS_IN;
    a[6] = 0; a[7] = 0; a[8] = 0; a[9] = DNS_PORTAL_TTL_S;
    a[10] = 0; a[11] = 4;
    memcpy(&a[12], &s_ap_ip, 4);                     // already network byte order
    buf[7] = 1;                                      // ANCOUNT = 1
    return qend + 16;
}

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind :53 failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "captive DNS on :53, TTL %d s", DNS_PORTAL_TTL_S);

    static uint8_t buf[DNS_MAX_LEN];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        int out = build_response(buf, n);
        if (out > 0) {
            sendto(sock, buf, out, 0, (struct sockaddr *)&from, from_len);
            s_queries++;
        }
    }
}

esp_err_t dns_server_start(uint32_t ap_ip)
{
    s_ap_ip = ap_ip;
    return xTaskCreate(dns_task, "dns", 3072, NULL, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
