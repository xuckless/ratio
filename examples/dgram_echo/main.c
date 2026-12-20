// A UDP echo on libratio_driver (sys/driver.h) with what a QUIC server needs from UDP (driver
// 2.3): GRO in, GSO out, ECN kept, and each reply sent from the address its datagram came to,
// so a multi-homed host answers from the right one. Where the OS lacks GRO or packet info
// (sys/CONTRACT.md §8, "Datagram metadata") it says so and echoes without.
//
//   bazel run //examples/dgram_echo -- 7007          then: nc -u 127.0.0.1 7007
#include "sys/driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEPTH 16
#define ROOM 65536 // a GRO buffer holds up to 64 KB of coalesced datagrams

static const struct {
    uint32_t option;
    const char *name;
} OPTIONS[] = {{RATIO_OPT_GRO, "GRO"}, {RATIO_OPT_RECV_TOS, "the TOS (ECN)"}, {RATIO_OPT_PKTINFO, "the local address"}};

int main(int argc, char **argv) {
    struct ratio_addr at = {.family = RATIO_AF_INET, .port = (uint16_t)(argc > 1 ? atoi(argv[1]) : 7007)};
    int fd = ratio_bind_datagram(&at, sizeof at);
    int64_t d = ratio_driver_open(2 * DEPTH);
    if (fd < 0 || d < 0) return fprintf(stderr, "dgram_echo: %d %lld\n", fd, (long long)d), 1;
    for (size_t k = 0; k < sizeof OPTIONS / sizeof *OPTIONS; k++) {
        int r = ratio_set_option(fd, OPTIONS[k].option, 1);
        if (r) fprintf(stderr, "dgram_echo: without %s (%d)\n", OPTIONS[k].name, r);
    }
    // Users 1..DEPTH receive; DEPTH+1..2*DEPTH send the reply of the receive DEPTH below.
    struct ratio_op recv = {.fd = fd, .opcode = RATIO_RECVMSG, .len = ROOM};
    for (uint64_t u = 1; u <= DEPTH; u++) {
        recv.user = u;
        ratio_driver_push(d, &recv, NULL, 0);
    }
    static uint8_t reply[ROOM + sizeof(struct ratio_dgram)];
    fprintf(stderr, "dgram_echo: on port %u\n", at.port);
    for (;;) {
        ratio_driver_wait(d, 1);
        struct ratio_done done[2 * DEPTH];
        int n = ratio_driver_reap(d, done, 2 * DEPTH);
        for (int i = 0; i < n; i++) {
            uint64_t u = done[i].user;
            if (u > DEPTH) { // a reply went: its receive goes again
                ratio_driver_take(d, u, NULL, 0);
                recv.user = u - DEPTH;
                ratio_driver_push(d, &recv, NULL, 0);
                continue;
            }
            struct ratio_dgram got;
            int len = ratio_driver_take_msg(d, u, reply, ROOM, &got, sizeof got);
            if (done[i].result < 0 || len < 0) {
                recv.user = u;
                ratio_driver_push(d, &recv, NULL, 0);
                continue;
            }
            // Back to the sender, from where it came in, with its ECN mark, cut as it arrived:
            // a GRO buffer goes out as one GSO send of the same segments.
            struct ratio_dgram meta = {.peer = got.peer, .segment = got.segment, .local = got.local, .tos = got.tos, .ifindex = got.ifindex};
            memcpy(reply + len, &meta, sizeof meta);
            struct ratio_op send = {.user = u + DEPTH, .fd = fd, .opcode = RATIO_SENDMSG};
            if (ratio_driver_push(d, &send, reply, (size_t)len + sizeof meta) < 0) {
                recv.user = u;
                ratio_driver_push(d, &recv, NULL, 0);
            }
        }
    }
}
