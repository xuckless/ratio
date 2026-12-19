// A one-thread echo server on libratio_driver (sys/driver.h), to measure the driver's own
// choices apart from ratio's runtime: copies against lent buffers (THROUGHPUT_NERFS.md #3),
// SEND against SEND_ZC (#26). Not a server to use: it handles only what echo_load does.
//
//   make -C sys && cc -O2 -Isys -o driver_echo bench/driver_echo.c sys/build/libratio_driver.a
//   taskset -c 2 ./driver_echo PORT MODE
//
// Like uring_proto.c, it reads at most SZ bytes per connection (16 KB, or -DSZ=65536) and
// sends them all back before reading again. MODE, any of:
//   c  copy: push RECV and take its bytes into the connection's buffer, push SEND from it
//      (two memcpys per op pair, what ratio's runtime does)
//   l  lent: RECV and SEND straight from a lent buffer (push_buf, take_buf): no copy
//   z  SEND_ZC instead of SEND. Each connection has two buffers, so it receives into one
//      while the other waits for its send's notification
//   e  depth-first, as uring_proto's e: a wait(0) after each completion handled, and what
//      that completes is handled first. Otherwise one wait per batch submits everything
//      pushed and blocks for one completion, and the batch is handled oldest first.
//      Unbounded: a connection whose ops complete inline keeps the top, and the rest starve
//      (bench/PROFILE.md, "At 4e71b99")
// Each wait's completions go on a stack, oldest on top.
#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SZ
#define SZ 16384
#endif
#define CONNS 4096

// A user names a connection's buffer (low 32 bits, its held slot) and what the op was.
enum kind { RECV_OP = 1, SEND_OP, CLOSE_OP, LISTEN_OP, ACCEPT_OP };
#define USER(kind, slot) ((uint64_t)(kind) << 32 | (slot))

// Buffer k of connection c is held slot 2c + k + 1.
enum phase { IDLE, RECEIVING, SENDING, NOTIFYING };
struct conn {
    int fd, cur, closing; // fd 0: a free entry
    struct {
        enum phase phase;
        uint64_t id;  // lent: its id
        uint8_t *ptr; // lent: its bytes; copy: the connection's own
        size_t len, off;
    } buf[2];
};

static struct conn conns[CONNS];
static int64_t d;
static int lent, zc, depth;
static struct ratio_done done[1 << 16];
static uint8_t copies[CONNS][2][SZ];
// Buffers waiting for their send's notification, as held slots.
static uint32_t notifying[2 * CONNS];
static int nnotifying;

static void push_op(const struct ratio_op *op, const uint8_t *data, size_t len) {
    int r;
    while ((r = ratio_driver_push(d, op, data, len)) == -RATIO_EBUSY) ratio_driver_wait(d, 0);
    if (r) fprintf(stderr, "push: %d\n", r), exit(1);
}

static void push_lent(const struct ratio_op *op, uint64_t id, size_t len) {
    int r;
    while ((r = ratio_driver_push_buf(d, op, id, len)) == -RATIO_EBUSY) ratio_driver_wait(d, 0);
    if (r) fprintf(stderr, "push_buf: %d\n", r), exit(1);
}

static uint32_t slot(int c, int k) {
    return (uint32_t)(2 * c + k + 1);
}

// Receives into buffer k of connection c, its `cur`.
static void recv_into(int c, int k) {
    struct conn *n = &conns[c];
    n->buf[k].phase = RECEIVING;
    struct ratio_op op = {.user = USER(RECV_OP, slot(c, k)), .fd = n->fd, .len = SZ, .opcode = RATIO_RECV};
    if (lent) push_lent(&op, n->buf[k].id, SZ);
    else push_op(&op, NULL, 0);
}

// Sends what buffer k of connection c holds and hasn't sent.
static void send_from(int c, int k) {
    struct conn *n = &conns[c];
    n->buf[k].phase = SENDING;
    struct ratio_op op = {.user = USER(SEND_OP, slot(c, k)), .fd = n->fd, .opcode = zc ? RATIO_SEND_ZC : RATIO_SEND};
    size_t left = n->buf[k].len - n->buf[k].off;
    // A lent buffer sends from its start: a short send's rest moves down (rare).
    if (lent && n->buf[k].off) memmove(n->buf[k].ptr, n->buf[k].ptr + n->buf[k].off, left), n->buf[k].len = left, n->buf[k].off = 0;
    if (lent) push_lent(&op, n->buf[k].id, left);
    else push_op(&op, n->buf[k].ptr + n->buf[k].off, left);
}

static void close_conn(int c) {
    struct ratio_op op = {.user = USER(CLOSE_OP, slot(c, 0)), .fd = conns[c].fd, .opcode = RATIO_CLOSE};
    conns[c].closing = 1;
    push_op(&op, NULL, 0);
}

// Takes op `user`'s data: the bytes into the buffer (copy), or the buffer back (lent).
// -EBUSY while a SEND_ZC's notification hasn't come.
static int take(uint64_t user, int c, int k) {
    if (!lent) return ratio_driver_take(d, user, conns[c].buf[k].ptr, SZ);
    uint64_t id;
    uint8_t *ptr;
    size_t size;
    return ratio_driver_take_buf(d, user, &id, &ptr, &size);
}

// Reaps onto the stack above its n entries, the oldest on top; the new height.
static int reap_onto(int n) {
    int cap = (int)(sizeof done / sizeof *done) - n, got = ratio_driver_reap(d, done + n, cap < 256 ? (size_t)cap : 256);
    for (int i = 0; i < got / 2; i++) {
        struct ratio_done t = done[n + i];
        done[n + i] = done[n + got - 1 - i];
        done[n + got - 1 - i] = t;
    }
    return got > 0 ? n + got : n;
}

static void listen_again(int listener) {
    struct ratio_op op = {.user = USER(LISTEN_OP, 0), .fd = listener, .opcode = RATIO_READABLE};
    push_op(&op, NULL, 0);
}

int main(int argc, char **argv) {
    if (argc < 3) return fprintf(stderr, "usage: driver_echo PORT MODE\n"), 2;
    lent = strchr(argv[2], 'l') != NULL;
    zc = strchr(argv[2], 'z') != NULL;
    depth = strchr(argv[2], 'e') != NULL;
    d = ratio_driver_open(4096);
    int listener = ratio_tcp_listen(0x7f000001, (uint16_t)atoi(argv[1]), 1024);
    if (d < 0 || listener < 0) return fprintf(stderr, "open %lld, listen %d\n", (long long)d, listener), 1;
    listen_again(listener);
    for (;;) {
        ratio_driver_wait(d, 1);
        for (int n = reap_onto(0); n > 0;) {
            uint64_t user = done[--n].user;
            int32_t r = done[n].result;
            uint32_t s = (uint32_t)user;
            int c = s ? (int)(s - 1) / 2 : 0, k = s ? (int)(s - 1) % 2 : 0;
            switch ((enum kind)(user >> 32)) {
            case LISTEN_OP: {
                struct ratio_op op = {.user = USER(ACCEPT_OP, 0), .fd = listener, .opcode = RATIO_ACCEPT};
                push_op(&op, NULL, 0);
                break;
            }
            case ACCEPT_OP: {
                listen_again(listener);
                if (r < 0) break;
                int f = 0;
                while (f < CONNS && conns[f].fd > 0) f++;
                if (f == CONNS) return fprintf(stderr, "too many connections\n"), 1;
                conns[f] = (struct conn){.fd = r};
                for (int b = 0; b < 2; b++) {
                    if (lent && ratio_buf_alloc(d, SZ, &conns[f].buf[b].id, &conns[f].buf[b].ptr)) return 1;
                    if (!lent) conns[f].buf[b].ptr = copies[f][b];
                }
                recv_into(f, 0);
                break;
            }
            case RECV_OP:
                take(user, c, k);
                if (r <= 0) {
                    close_conn(c);
                    break;
                }
                conns[c].buf[k].len = (size_t)r;
                conns[c].buf[k].off = 0;
                send_from(c, k);
                break;
            case SEND_OP: {
                struct conn *m = &conns[c];
                if (r <= 0) {
                    // Wait for the data to come back before closing, so slots stay owned.
                    if (take(user, c, k) == -RATIO_EBUSY) notifying[nnotifying++] = s;
                    close_conn(c);
                    break;
                }
                m->buf[k].off += (size_t)r;
                int busy = take(user, c, k) == -RATIO_EBUSY;
                m->buf[k].phase = busy ? NOTIFYING : IDLE;
                if (busy) notifying[nnotifying++] = s;
                // A short send sends the rest from the same buffer, after its notification.
                if (m->buf[k].off < m->buf[k].len) {
                    if (!busy) send_from(c, k);
                    break;
                }
                m->cur ^= 1;
                // The other buffer may still wait for its notification: then receive after it.
                if (m->buf[m->cur].phase == IDLE) recv_into(c, m->cur);
                break;
            }
            case CLOSE_OP:
                // Its buffers go, but those still waiting for a notification: they go after it.
                for (int b = 0; b < 2 && lent; b++) {
                    if (conns[c].buf[b].phase != NOTIFYING) ratio_buf_free(d, conns[c].buf[b].id);
                }
                conns[c].fd = 0;
                break;
            }
            if (depth && ratio_driver_wait(d, 0) >= 0) n = reap_onto(n);
        }
        // Buffers whose notification came: the connection may receive into them again.
        for (int i = 0; i < nnotifying;) {
            uint32_t s = notifying[i];
            int c = (int)(s - 1) / 2, k = (int)(s - 1) % 2;
            if (take(USER(SEND_OP, s), c, k) == -RATIO_EBUSY) {
                i++;
                continue;
            }
            notifying[i] = notifying[--nnotifying];
            conns[c].buf[k].phase = IDLE;
            if (conns[c].closing) {
                if (lent) ratio_buf_free(d, conns[c].buf[k].id);
                continue;
            }
            // The rest of a short send; or the receive that waited for this buffer (`cur`).
            if (conns[c].buf[k].off < conns[c].buf[k].len) send_from(c, k);
            else if (conns[c].cur == k) recv_into(c, k);
        }
    }
}
