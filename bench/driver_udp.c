// Datagrams on a connected UDP socket through libratio_driver (sys/driver.h): RECVFROM, which
// copies and converts a sender the socket already knows, against RECV_DGRAM, which asks for
// none (THROUGHPUT_NERFS.md #20, #21). The receiver is one thread; the sender, another
// process, sends from PORT+1 to PORT on 127.0.0.1 with plain send(2).
//
//   make -C sys && cc -O2 -Isys -o driver_udp bench/driver_udp.c sys/build/libratio_driver.a -lpthread
//   taskset -c 2 ./driver_udp recv PORT MODE FILE &   # MODE: f (RECVFROM) or d (RECV_DGRAM)
//   taskset -c 16-27 ./driver_udp send PORT SIZE SECONDS FILE
//
// The receiver keeps DEPTH receives in flight, takes each with take_msg as ratio's runtime
// does, and counts the bytes from 1.0 s to 3.5 s after the first datagram, then writes
// "throughput MODE SIZE MB/s" to FILE. The sender prints FILE when it is done, so a harness
// that reads the load's output reads the receiver's rate.
#include "driver.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DEPTH 64
#define ROOM 2048
#define SENDERS 2

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static struct ratio_addr loopback(uint16_t port) {
    struct ratio_addr a = {.family = RATIO_AF_INET, .port = port};
    memcpy(a.bytes, (uint8_t[]){127, 0, 0, 1}, 4);
    return a;
}

// One end: bound to `port`, connected to `peer`.
static int end(uint16_t port, uint16_t peer) {
    struct ratio_addr at = loopback(port), to = loopback(peer);
    int fd = ratio_bind_datagram(&at, sizeof at);
    if (fd < 0 || ratio_connect_datagram(fd, &to, sizeof to) < 0) {
        fprintf(stderr, "socket on %u: %d\n", port, fd);
        exit(1);
    }
    return fd;
}

static int receive(uint16_t port, uint32_t opcode, const char *file) {
    int fd = end(port, port + 1);
    int64_t d = ratio_driver_open(256);
    static uint8_t buf[ROOM];
    struct ratio_msg msg;
    for (uint64_t u = 1; u <= DEPTH; u++) {
        struct ratio_op op = {.user = u, .len = ROOM, .fd = fd, .opcode = opcode};
        ratio_driver_push(d, &op, NULL, 0);
    }
    double first = 0, from = 0;
    uint64_t bytes = 0;
    struct ratio_done done[DEPTH];
    for (;;) {
        ratio_driver_wait(d, 1);
        int n = ratio_driver_reap(d, done, DEPTH);
        for (int i = 0; i < n; i++) {
            ratio_driver_take_msg(d, done[i].user, buf, ROOM, &msg, sizeof msg);
            double t = now();
            if (!first) first = t;
            if (t - first >= 1.0 && !from) from = t;
            if (from && done[i].result > 0) bytes += (uint64_t)done[i].result;
            if (from && t - first >= 3.5) {
                FILE *f = fopen(file, "w");
                fprintf(f, "throughput %s 0 %.1f\n", opcode == RATIO_RECVFROM ? "recvfrom" : "recv_dgram", (double)bytes / (t - from) / 1e6);
                fclose(f);
                return 0;
            }
            struct ratio_op op = {.user = done[i].user, .len = ROOM, .fd = fd, .opcode = opcode};
            ratio_driver_push(d, &op, NULL, 0);
        }
    }
}

static int send_fd;
static size_t send_size;
static double send_until;

static void *sender(void *unused) {
    (void)unused;
    static _Thread_local uint8_t buf[ROOM];
    while (now() < send_until)
        for (int i = 0; i < 1024; i++) send(send_fd, buf, send_size, MSG_DONTWAIT);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "recv"))
        return receive((uint16_t)atoi(argv[2]), argv[3][0] == 'd' ? RATIO_RECV_DGRAM : RATIO_RECVFROM, argv[4]);
    if (argc != 6 || strcmp(argv[1], "send")) {
        fprintf(stderr, "usage: driver_udp recv PORT f|d FILE, or send PORT SIZE SECONDS FILE\n");
        return 2;
    }
    uint16_t port = (uint16_t)atoi(argv[2]);
    send_fd = end(port + 1, port);
    send_size = (size_t)atoi(argv[3]);
    send_until = now() + atof(argv[4]);
    pthread_t t[SENDERS];
    for (int i = 0; i < SENDERS; i++) pthread_create(&t[i], NULL, sender, NULL);
    for (int i = 0; i < SENDERS; i++) pthread_join(t[i], NULL);
    usleep(200000);
    char line[128] = "throughput none 0 0\n";
    FILE *f = fopen(argv[5], "r");
    if (f) {
        if (!fgets(line, sizeof line, f)) strcpy(line, "throughput none 0 0\n");
        fclose(f);
        remove(argv[5]);
    }
    fputs(line, stdout);
    return 0;
}
