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
//   eN depth-first: a wait(0) after each completion handled, and what that reaps goes to
//      the head of the queue, ahead of the batch, so a connection whose ops complete
//      inline is served again at once; but once a connection has had N completions in a
//      row put at the head, its next goes to the tail and its count restarts. An echo is
//      two completions per message, so e8 is the io_uring twin of epoll_echo's READS 4,
//      and e4 of ratio's cap of 4 task runs. e alone: no bound, and a few connections starve the rest
//      (bench/PROFILE.md, "At 4e71b99")
//   m  multishot: one RECV_MULTI per connection into the driver's buffer ring (RING buffers
//      of SZ, 4096 by default), each completion's buffer lent out (take_buf), sent straight
//      from it with push_buf, then freed back to the ring. A connection keeps receiving while
//      it sends, one send at a time, in order; the ring is the only bound on what it holds.
//      A ring run dry ends a connection's RECV_MULTI with -ENOBUFS: re-armed once buffers come
//      back. Implies l. Needs the multishot2 branch's driver (below)
// Otherwise one wait per batch submits everything pushed and blocks for one completion,
// and the batch is handled oldest first (FIFO).
#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SZ
#define SZ 16384
#endif
// m needs the driver of the local `multishot2` branch (ABI 2.3, not landed: bench/PROFILE.md,
// "Multishot recv"). Against main's driver, m is refused at start.
#ifndef RATIO_DONE_MORE
#define RATIO_DONE_MORE 0
#define RATIO_RECV_MULTI RATIO_OPCODES
static int ratio_buf_ring(int64_t d, uint32_t count, uint32_t size) {
    (void)d, (void)count, (void)size;
    return -RATIO_EOPNOTSUPP;
}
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
static int lent, zc, depth, cap, multi;
// m: buffers received and not yet sent, a list per connection through `pend`, and the ring's
// buffers the kernel has; connections whose RECV_MULTI ran dry, to arm again.
#define RING_MAX 32768
static struct pend { uint64_t id; uint8_t *ptr; size_t len; int next; } pend[RING_MAX];
static int pend_free = -1, ring_count = 4096, ring_free;
static struct { int first, last, armed, sending, starved; } mconn[CONNS];
static int starved[CONNS], nstarved;
// Reaped completions waiting to be handled, a ring handled from its head.
#define QUEUE (1 << 16)
static struct ratio_done queue[QUEUE];
static uint32_t head, tail;
// Completions each connection has had put at the head in a row (eN).
static int runs[CONNS];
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

static int conn_of(uint64_t user) {
    uint32_t s = (uint32_t)user;
    return s ? (int)(s - 1) / 2 : 0;
}

// Reaps a batch into the queue: at the tail (FIFO), or, for the completions of a depth-first
// step, at the head while their connection is under the cap, else at the tail.
static void reap_into(int step) {
    struct ratio_done got[256];
    int n = ratio_driver_reap(d, got, 256), front[256];
    for (int i = 0; i < n; i++) {
        int c = conn_of(got[i].user);
        front[i] = step && (!cap || runs[c] < cap);
        runs[c] = front[i] ? runs[c] + 1 : 0;
        if (!front[i]) queue[tail++ % QUEUE] = got[i];
    }
    for (int i = n - 1; i >= 0; i--) {
        if (front[i]) queue[--head % QUEUE] = got[i];
    }
}

// m: arms connection c's RECV_MULTI.
static void arm(int c) {
    struct ratio_op op = {.user = USER(RECV_OP, slot(c, 0)), .fd = conns[c].fd, .opcode = RATIO_RECV_MULTI};
    mconn[c].armed = 1;
    push_op(&op, NULL, 0);
}

// m: sends connection c's oldest received buffer, from where its last send stopped.
static void send_next(int c) {
    struct pend *p = &pend[mconn[c].first];
    struct ratio_op op = {.user = USER(SEND_OP, slot(c, 1)), .fd = conns[c].fd, .opcode = RATIO_SEND};
    mconn[c].sending = 1;
    push_lent(&op, p->id, p->len);
}

// m: frees connection c's received buffers not yet sent, and the entry once its close,
// receive and send are all done.
static void drop(int c) {
    while (mconn[c].first >= 0 && !mconn[c].sending) {
        int i = mconn[c].first;
        mconn[c].first = pend[i].next;
        ratio_buf_free(d, pend[i].id), ring_free++;
        pend[i].next = pend_free, pend_free = i;
    }
    if (mconn[c].first < 0) mconn[c].last = -1;
    mconn[c].starved = 0;
    if (conns[c].closing == 2 && !mconn[c].armed && !mconn[c].sending) conns[c].fd = 0, conns[c].closing = 0;
}

static void listen_again(int listener) {
    struct ratio_op op = {.user = USER(LISTEN_OP, 0), .fd = listener, .opcode = RATIO_READABLE};
    push_op(&op, NULL, 0);
}

int main(int argc, char **argv) {
    if (argc < 3) return fprintf(stderr, "usage: driver_echo PORT MODE\n"), 2;
    lent = strchr(argv[2], 'l') != NULL;
    zc = strchr(argv[2], 'z') != NULL;
    multi = strchr(argv[2], 'm') != NULL;
    lent |= multi;
    if (getenv("RING")) ring_count = atoi(getenv("RING"));
    char *e = strchr(argv[2], 'e');
    depth = e != NULL;
    cap = e ? atoi(e + 1) : 0;
    d = ratio_driver_open(4096);
    int listener = ratio_tcp_listen(0x7f000001, (uint16_t)atoi(argv[1]), 1024);
    if (d < 0 || listener < 0) return fprintf(stderr, "open %lld, listen %d\n", (long long)d, listener), 1;
    if (multi && ratio_buf_ring(d, (uint32_t)ring_count, SZ)) return fprintf(stderr, "no buffer ring\n"), 1;
    for (int i = 0; multi && i < ring_count; i++) pend[i].next = pend_free, pend_free = i;
    ring_free = ring_count;
    listen_again(listener);
    for (;;) {
        ratio_driver_wait(d, 1);
        reap_into(0);
        while (head != tail) {
            uint64_t user = queue[head % QUEUE].user;
            int32_t r = queue[head++ % QUEUE].result;
            uint32_t s = (uint32_t)user;
            int c = conn_of(user), k = s ? (int)(s - 1) % 2 : 0;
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
                if (multi) {
                    mconn[f].first = mconn[f].last = -1;
                    arm(f);
                    break;
                }
                for (int b = 0; b < 2; b++) {
                    if (lent && ratio_buf_alloc(d, SZ, &conns[f].buf[b].id, &conns[f].buf[b].ptr)) return 1;
                    if (!lent) conns[f].buf[b].ptr = copies[f][b];
                }
                recv_into(f, 0);
                break;
            }
            case RECV_OP:
                if (multi) {
                    // Whatever landed, in order: completions may be handled out of order.
                    struct pend got;
                    int n;
                    while ((n = ratio_driver_take_buf(d, user, &got.id, &got.ptr, &got.len)) >= 0) {
                        ring_free--;
                        int i = pend_free;
                        pend_free = pend[i].next;
                        pend[i] = (struct pend){got.id, got.ptr, (size_t)n, -1};
                        if (mconn[c].last >= 0) pend[mconn[c].last].next = i;
                        else mconn[c].first = i;
                        mconn[c].last = i;
                    }
                    int more = (queue[(head - 1) % QUEUE].flags & RATIO_DONE_MORE) != 0;
                    // Only its last completion ends it: the others may be handled after it.
                    mconn[c].armed &= more;
                    if (conns[c].closing) drop(c);
                    else if (!more && r == -RATIO_ENOBUFS) starved[nstarved++] = c, mconn[c].starved = 1;
                    else if (!more && r > 0) arm(c);
                    else if (!more) close_conn(c);
                    if (!conns[c].closing && !mconn[c].sending && mconn[c].first >= 0) send_next(c);
                    break;
                }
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
                if (multi) {
                    struct pend *p = &pend[mconn[c].first];
                    struct pend back;
                    ratio_driver_take_buf(d, user, &back.id, &back.ptr, &back.len);
                    mconn[c].sending = 0;
                    // A short send's rest moves down and goes again.
                    if (r > 0 && (size_t)r < p->len && !conns[c].closing) {
                        memmove(p->ptr, p->ptr + r, p->len - (size_t)r);
                        p->len -= (size_t)r;
                        send_next(c);
                        break;
                    }
                    int i = mconn[c].first;
                    mconn[c].first = pend[i].next;
                    if (mconn[c].first < 0) mconn[c].last = -1;
                    ratio_buf_free(d, p->id), ring_free++;
                    pend[i].next = pend_free, pend_free = i;
                    if (r <= 0 && !conns[c].closing) close_conn(c);
                    if (conns[c].closing) drop(c);
                    else if (mconn[c].first >= 0) send_next(c);
                    break;
                }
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
                if (multi) {
                    conns[c].closing = 2;
                    drop(c);
                    break;
                }
                // Its buffers go, but those still waiting for a notification: they go after it.
                for (int b = 0; b < 2 && lent; b++) {
                    if (conns[c].buf[b].phase != NOTIFYING) ratio_buf_free(d, conns[c].buf[b].id);
                }
                conns[c].fd = 0;
                break;
            }
            if (depth && ratio_driver_wait(d, 0) >= 0) reap_into(1);
        }
        // m: connections whose ring ran dry receive again once buffers came back.
        while (nstarved && ring_free > 0) {
            int c = starved[--nstarved];
            // One that closed meanwhile is no longer starved.
            if (mconn[c].starved && !conns[c].closing) arm(c);
            mconn[c].starved = 0;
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
