// QUIC-sized datagrams (1200 bytes) through libratio_driver (sys/driver.h, 2.3): one process,
// pinned, sends or receives as fast as it can for SECONDS, and prints its datagrams per second,
// MB/s and its own CPU ms per MB (getrusage: user and system, the loopback's softirq work charged
// to it included), over the window from 1 s on. A helper on other CPUs makes or takes the
// traffic with plain syscalls: `blast` sends GSO bursts, `sink` drains with GRO.
//
//   make -C sys && cc -O2 -Isys -o driver_quic bench/driver_quic.c sys/build/libratio_driver.a -lpthread
//   taskset -c 16-27 ./driver_quic sink PORT SECONDS &   taskset -c 2 ./driver_quic send PORT MODE SECONDS
//   taskset -c 16-27 ./driver_quic blast PORT SECONDS &  taskset -c 2 ./driver_quic recv PORT MODE SECONDS
//
// RATIO_BACKEND=uring or epoll picks the driver's backend. bench/quic.sh runs the whole matrix.
#define _GNU_SOURCE
#include "driver.h"

#include <netinet/in.h>
#include <netinet/udp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif

#define DATAGRAM 1200
#define BURST 40 // datagrams per GSO send: 48000 bytes
#define ROOM 65536

// How the measured process moves datagrams: ops in flight, datagrams per SENDMSG (GSO), and
// whether a RECVMSG takes GRO's coalesced buffers.
static const struct {
    const char *name;
    int depth, segments, gro;
} MODES[] = {
    {"single", 1, 1, 0}, // one op in flight: push, wait, reap
    {"batch", 64, 1, 0}, // 64 in flight, pushed and reaped together
    {"gso", 8, BURST, 1}, // send: GSO bursts; recv: GRO
};

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static double cpu(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

static struct ratio_addr loopback(uint16_t port) {
    struct ratio_addr a = {.family = RATIO_AF_INET, .port = port};
    memcpy(a.bytes, (uint8_t[]){127, 0, 0, 1}, 4);
    return a;
}

static int bound(uint16_t port) {
    struct ratio_addr at = loopback(port);
    int fd = ratio_bind_datagram(&at, sizeof at);
    if (fd < 0) {
        fprintf(stderr, "bind %u: %d\n", port, fd);
        exit(1);
    }
    ratio_set_option(fd, RATIO_OPT_RCVBUF, 8 << 20);
    ratio_set_option(fd, RATIO_OPT_SNDBUF, 8 << 20);
    return fd;
}

// The measured side: keeps the mode's ops in flight on a driver for `seconds`.
static int measure(int sends, uint16_t port, int m, double seconds) {
    int fd = bound(sends ? port + 1 : port);
    if (!sends && MODES[m].gro && ratio_set_option(fd, RATIO_OPT_GRO, 1) < 0) return fprintf(stderr, "no GRO\n"), 1;
    int64_t d = ratio_driver_open(256);
    static uint8_t data[BURST * DATAGRAM + sizeof(struct ratio_dgram)], out[ROOM];
    size_t payload = (size_t)MODES[m].segments * DATAGRAM;
    struct ratio_dgram meta = {.peer = loopback(port), .segment = MODES[m].segments > 1 ? DATAGRAM : 0}, got;
    memcpy(data + payload, &meta, sizeof meta);
    struct ratio_op op = {.fd = fd, .opcode = sends ? RATIO_SENDMSG : RATIO_RECVMSG, .len = MODES[m].gro ? ROOM : 2048};
    for (int u = 1; u <= MODES[m].depth; u++) {
        op.user = (uint64_t)u;
        ratio_driver_push(d, &op, data, payload + sizeof meta);
    }
    double start = now(), from = 0, cpu_from = 0;
    uint64_t datagrams = 0, bytes = 0;
    struct ratio_done done[64];
    for (;;) {
        // Bounded, so the window ends when the helper's traffic does.
        ratio_driver_wait_min(d, 1, 0, 100000000);
        int n = ratio_driver_reap(d, done, 64);
        double t = now();
        if (!from && t - start >= 1.0) from = t, cpu_from = cpu(), datagrams = bytes = 0;
        if (t - start >= seconds) break;
        for (int i = 0; i < n; i++) {
            int r = ratio_driver_take_msg(d, done[i].user, out, sizeof out, &got, sizeof got);
            if (done[i].result > 0) {
                uint32_t segment = sends ? (uint32_t)DATAGRAM : got.segment ? got.segment : (uint32_t)done[i].result;
                datagrams += ((uint64_t)done[i].result + segment - 1) / segment;
                bytes += (uint64_t)done[i].result;
            }
            (void)r;
            op.user = done[i].user;
            ratio_driver_push(d, &op, data, payload + sizeof meta);
        }
    }
    double span = now() - from, used = cpu() - cpu_from, mb = (double)bytes / 1e6;
    printf("%s %s %.0f %.1f %.3f\n", sends ? "send" : "recv", MODES[m].name, (double)datagrams / span, mb / span, used * 1000 / mb);
    return 0;
}

// The helpers: plain syscalls, as fast as the kernel goes, on other CPUs.
static int helper_fd;
static double helper_until;

static void *blast(void *unused) {
    (void)unused;
    static _Thread_local uint8_t burst[BURST * DATAGRAM];
    char control[CMSG_SPACE(sizeof(uint16_t))] = {0};
    struct iovec iov = {burst, sizeof burst};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    *c = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(uint16_t)), .cmsg_level = IPPROTO_UDP, .cmsg_type = UDP_SEGMENT};
    uint16_t segment = DATAGRAM;
    memcpy(CMSG_DATA(c), &segment, sizeof segment);
    while (now() < helper_until)
        for (int i = 0; i < 256; i++) sendmsg(helper_fd, &m, MSG_DONTWAIT);
    return NULL;
}

static void *sink(void *unused) {
    (void)unused;
    static _Thread_local uint8_t buf[ROOM];
    while (now() < helper_until) recv(helper_fd, buf, sizeof buf, MSG_DONTWAIT);
    return NULL;
}

int main(int argc, char **argv) {
    int m = -1;
    for (int k = 0; argc == 5 && k < (int)(sizeof MODES / sizeof *MODES); k++) m = strcmp(argv[3], MODES[k].name) ? m : k;
    if (argc == 5 && m >= 0 && (!strcmp(argv[1], "send") || !strcmp(argv[1], "recv")))
        return measure(!strcmp(argv[1], "send"), (uint16_t)atoi(argv[2]), m, atof(argv[4]));
    if (argc != 4 || (strcmp(argv[1], "blast") && strcmp(argv[1], "sink"))) {
        fprintf(stderr, "usage: driver_quic send|recv PORT single|batch|gso SECONDS, or blast|sink PORT SECONDS\n");
        return 2;
    }
    uint16_t port = (uint16_t)atoi(argv[2]);
    int blasts = !strcmp(argv[1], "blast");
    helper_fd = bound(blasts ? port + 1 : port);
    struct ratio_addr to = loopback(port);
    if (blasts) ratio_connect_datagram(helper_fd, &to, sizeof to);
    else ratio_set_option(helper_fd, RATIO_OPT_GRO, 1);
    helper_until = now() + atof(argv[3]);
    pthread_t t[2];
    for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, blasts ? blast : sink, NULL);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    return 0;
}
