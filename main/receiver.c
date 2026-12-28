// SPDX-License-Identifier: Apache-2.0
// IPv4, single-stream iPerf 2 receiver. Each transport has its own socket.
#include "receiver.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#define now_us esp_timer_get_time
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}
#endif

#define PORT 5001
static int listener(int kind) {
    int fd = socket(AF_INET, kind, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(PORT)};
#ifndef ESP_PLATFORM
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        (kind == SOCK_STREAM && listen(fd, 2))) {
        close(fd);
        return -1;
    }
    return fd;
}

static void summary(const char *kind, uint64_t bytes, int64_t duration) {
    if (duration > 0)
        printf("%s RX %llu kbit/s\n", kind, (unsigned long long)(bytes * 8000 / duration));
}

static void tcp_receive(void *arg) {
    int server = (intptr_t)arg;
    static uint8_t buf[8192];
    for (;;) {
        int fd = accept(server, NULL, NULL);
        if (fd < 0) { usleep(50000); continue; }
        struct timeval timeout = {.tv_sec = 10};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        uint64_t bytes = 0;
        int64_t start = now_us();
        int n;
        while ((n = recv(fd, buf, sizeof(buf), 0)) > 0) bytes += n;
        close(fd);
        summary("TCP", bytes, now_us() - start);
    }
}

struct session {
    struct sockaddr_in peer;
    bool active, finished;
    uint32_t next, gaps, reordered;
    int64_t start, last, transit, jitter;
    uint64_t bytes;
    uint32_t reply[14];
};

static void udp_receive(void *arg) {
    int fd = (intptr_t)arg;
    uint32_t packet[400];
    struct session s = {0};
    for (;;) {
        struct sockaddr_in from = {0};
        socklen_t size = sizeof(from);
        int n = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&from, &size);
        if (n < 0) { usleep(50000); continue; }
        if (n < 16) continue;
        int64_t t = now_us();
        int32_t id = (int32_t)ntohl(packet[0]);
        bool same = from.sin_addr.s_addr == s.peer.sin_addr.s_addr &&
                    from.sin_port == s.peer.sin_port;
        if (id < 0) {
            if (!same || (!s.active && !s.finished)) continue;
            // Re-send the cached report when the final acknowledgement was lost.
            if (s.active) {
                int64_t elapsed = t - s.start;
                uint32_t count = 0u - (uint32_t)id;
                if (count > s.next) s.gaps += count - s.next;
                uint32_t stats[] = {0x80000000u, s.bytes >> 32, (uint32_t)s.bytes,
                    elapsed / 1000000, elapsed % 1000000, s.gaps, s.reordered,
                    count, s.jitter / 1000000, s.jitter % 1000000};
                for (int i = 0; i < 10; ++i) s.reply[i+4] = htonl(stats[i]);
                summary("UDP", s.bytes, elapsed);
                s.active = false;
                s.finished = true;
            }
            memcpy(s.reply, packet, 16);
            sendto(fd, s.reply, sizeof(s.reply), 0, (struct sockaddr *)&from, size);
            continue;
        }
        // A fresh sender or a sequence restart must not inherit stale statistics.
        if (!s.active || !same || id == 0 || t - s.last > 5000000) {
            s = (struct session){.peer = from, .active = true, .start = t,
                                 .next = id == 0 ? 0 : 1};
        }
        uint32_t seq = id;
        if (seq >= s.next) {
            s.gaps += seq - s.next;
            s.next = seq + 1;
        } else {
            ++s.reordered;
            if (s.gaps) --s.gaps;
        }
        int64_t transit = t - (int64_t)ntohl(packet[1]) * 1000000 - ntohl(packet[2]);
        if (s.bytes) s.jitter += (llabs(transit - s.transit) - s.jitter) / 16;
        s.transit = transit;
        s.bytes += n;
        s.last = t;
    }
}

#ifdef ESP_PLATFORM
bool receivers_start(void) {
    static bool tcp, udp;
    if (!tcp) {
        int fd = listener(SOCK_STREAM);
        if (fd < 0) return false;
        tcp = xTaskCreate(tcp_receive, "iperf_tcp", 4096, (void *)(intptr_t)fd, 5, NULL) == pdPASS;
        if (!tcp) { close(fd); return false; }
    }
    if (!udp) {
        int fd = listener(SOCK_DGRAM);
        if (fd < 0) return false;
        udp = xTaskCreate(udp_receive, "iperf_udp", 6144, (void *)(intptr_t)fd, 5, NULL) == pdPASS;
        if (!udp) close(fd);
    }
    return udp;
}
#else
int main(int argc, char **argv) {
    bool udp = argc > 1 && strcmp(argv[1], "udp") == 0;
    int fd = listener(udp ? SOCK_DGRAM : SOCK_STREAM);
    if (fd < 0) return 1;
    puts("ready");
    fflush(stdout);
    (udp ? udp_receive : tcp_receive)((void *)(intptr_t)fd);
}
#endif
