/* TCP throughput job, see net_test.h.
 *
 * Wire protocol (one TCP connection per run, the device connects to the PC):
 *   device -> PC   "S1NET TX <seconds>\n"   then data until the time is up, then FIN
 *   device -> PC   "S1NET RX <seconds>\n"   then the PC sends data for <seconds> and closes
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "common.h"
#include "evt.h"
#include "net_test.h"
#include "wifi_link.h"

#define NET_BUF_BYTES  (16 * 1024)
#define NET_REPORT_US  (5 * 1000000LL)

static volatile bool s_running;
static volatile bool s_stop;
static struct {
    bool tx;
    char ip[16];
    uint16_t port;
    uint32_t seconds;
} s_args;

static unsigned mbit_x100(uint64_t bytes, int64_t us)
{
    /* Mbit/s x 100 = bytes * 8 / us * 100 */
    return us <= 0 ? 0 : (unsigned)(bytes * 800ULL / (uint64_t)us);
}

static void net_task(void *arg)
{
    (void)arg;
    const bool tx = s_args.tx;
    uint8_t *buf = heap_caps_malloc(NET_BUF_BYTES, MALLOC_CAP_SPIRAM);
    int sock = -1;
    uint64_t total = 0;
    unsigned min_rate = UINT32_MAX;
    unsigned max_rate = 0;
    unsigned stalls = 0; /* 5 s intervals with no data at all */
    const char *end_reason = "time up";

    if (buf == NULL) {
        printf("[net] out of memory\n");
        goto out;
    }
    for (int i = 0; i < NET_BUF_BYTES; i++) {
        buf[i] = (uint8_t)(i * 31 + 7);
    }

    sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        printf("[net] socket() failed: errno %d\n", errno);
        goto out;
    }
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dst = { 0 };
    dst.sin_family = AF_INET;
    dst.sin_port = htons(s_args.port);
    if (inet_pton(AF_INET, s_args.ip, &dst.sin_addr) != 1) {
        printf("[net] \"%s\" is not an IPv4 address\n", s_args.ip);
        goto out;
    }
    printf("[net] connecting to %s:%u ...\n", s_args.ip, s_args.port);
    if (connect(sock, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
        printf("[net] connect failed: errno %d. Is tools/net_peer.py running on the PC, and does the\n"
               "      PC firewall allow TCP port %u?\n", errno, s_args.port);
        goto out;
    }

    char hdr[40];
    const int hdr_len = snprintf(hdr, sizeof(hdr), "S1NET %s %lu\n", tx ? "TX" : "RX", (unsigned long)s_args.seconds);
    if (send(sock, hdr, hdr_len, 0) != hdr_len) {
        printf("[net] sending the header failed: errno %d\n", errno);
        goto out;
    }
    evt_log("NET", "%s start %s:%u %lu s", tx ? "tx" : "rx", s_args.ip, s_args.port, (unsigned long)s_args.seconds);
    printf("[net] %s for %lu s (device %s)\n", tx ? "TX" : "RX", (unsigned long)s_args.seconds,
           tx ? "sends" : "receives");

    const int64_t t0 = s1_now_us();
    const int64_t t_end = t0 + (int64_t)s_args.seconds * 1000000LL;
    int64_t t_mark = t0;
    uint64_t mark_bytes = 0;

    for (;;) {
        const int64_t now = s1_now_us();
        if (s_stop) {
            end_reason = "stopped by command";
            break;
        }
        if (now - t_mark >= NET_REPORT_US) {
            const unsigned rate = mbit_x100(total - mark_bytes, now - t_mark);
            const unsigned avg = mbit_x100(total, now - t0);
            if (rate < min_rate) {
                min_rate = rate;
            }
            if (rate > max_rate) {
                max_rate = rate;
            }
            if (total == mark_bytes) {
                stalls++;
            }
            printf("[net] %s %4lld s: %u.%02u Mbit/s now, %u.%02u average\n", tx ? "tx" : "rx",
                   (long long)((now - t0) / 1000000), rate / 100, rate % 100, avg / 100, avg % 100);
            t_mark = now;
            mark_bytes = total;
        }
        if (tx) {
            if (now >= t_end) {
                break;
            }
            const int n = send(sock, buf, NET_BUF_BYTES, 0);
            if (n > 0) {
                total += (uint64_t)n;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                printf("[net] send failed: errno %d\n", errno);
                end_reason = "send error";
                break;
            }
        } else {
            /* the PC stops by itself; allow some slack before giving up on it */
            if (now >= t_end + 10 * 1000000LL) {
                end_reason = "peer did not close";
                break;
            }
            const int n = recv(sock, buf, NET_BUF_BYTES, 0);
            if (n > 0) {
                total += (uint64_t)n;
            } else if (n == 0) {
                end_reason = "peer closed";
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                printf("[net] recv failed: errno %d\n", errno);
                end_reason = "receive error";
                break;
            }
        }
    }

    const int64_t dt = s1_now_us() - t0;
    const unsigned avg = mbit_x100(total, dt);
    if (min_rate == UINT32_MAX) {
        min_rate = avg;
        max_rate = avg;
    }
    printf("[net] RESULT %s: %llu MB in %lld.%lld s = %u.%02u Mbit/s average; 5 s intervals min %u.%02u, "
           "max %u.%02u; stalled intervals %u; ended: %s\n",
           tx ? "TX" : "RX", (unsigned long long)(total / 1048576ULL), (long long)(dt / 1000000),
           (long long)((dt % 1000000) / 100000), avg / 100, avg % 100, min_rate / 100, min_rate % 100,
           max_rate / 100, max_rate % 100, stalls, end_reason);
    evt_log("NET", "%s done avg %u.%02u min %u.%02u Mbit/s stalls %u (%s)", tx ? "tx" : "rx", avg / 100,
            avg % 100, min_rate / 100, min_rate % 100, stalls, end_reason);

out:
    if (sock >= 0) {
        shutdown(sock, SHUT_RDWR);
        close(sock);
    }
    free(buf);
    s_running = false;
    vTaskDelete(NULL);
}

esp_err_t net_test_start(bool tx, const char *ip, uint16_t port, uint32_t seconds)
{
    if (s_running) {
        printf("a network test is already running (\"net stop\" ends it)\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (!wifi_link_is_connected()) {
        printf("Wi-Fi is not connected: \"wifi join\" first\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (seconds == 0 || seconds > 24 * 3600) {
        printf("seconds must be 1..86400\n");
        return ESP_ERR_INVALID_ARG;
    }
    s_args.tx = tx;
    strlcpy(s_args.ip, ip, sizeof(s_args.ip));
    s_args.port = port;
    s_args.seconds = seconds;
    s_stop = false;
    s_running = true;
    if (xTaskCreate(net_task, "net_test", 4096, NULL, 5, NULL) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void net_test_stop(void)
{
    s_stop = true;
}

bool net_test_running(void)
{
    return s_running;
}
