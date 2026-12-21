// A one-thread io_uring echo, to measure io_uring features and submission orders apart from
// ratio's runtime (README.md, "io_uring features and submission order"). Not a server to use:
// it handles only what echo_load does.
//
//   cc -O2 -o uring_proto bench/uring_proto.c && taskset -c 2 ./uring_proto PORT FLAGS
//
// Like the other servers it reads at most 16 KB per connection and writes it all back before
// reading again (except with m). One enter per loop turn submits everything queued and waits
// for one completion. FLAGS, any of:
//   c  copy in and out of a driver-owned buffer pool, as ratio's driver does
//   f  registered files (IOSQE_FIXED_FILE)    r  registered ring fd    n  IORING_SETUP_NO_SQARRAY
//   m  multishot RECV over a provided-buffer ring (NB buffers; reads ahead of the sends)
//   e  depth-first: enter after each completion handled, and handle what that completes first
//   q  as e, but what completes goes behind the completions already waiting (FIFO)
//   b  registered buffers: each connection's buffer is a slot of one IORING_REGISTER_BUFFERS
//      arena (at most 8 MB, the default RLIMIT_MEMLOCK), read and written with READ_FIXED and
//      WRITE_FIXED, so the kernel doesn't pin and unpin the pages on every op
//   p  SQPOLL: a kernel thread (iou-sqp, pinned to CPU SQCPU, 4 unless built with -DSQCPU=n)
//      takes the SQEs, so the loop enters only to wait; instead of DEFER_TASKRUN, which it excludes
//   z  zero-copy send (SEND_ZC). Each connection has two buffers: it reads into one while the
//      other waits for its sends' notifications, and reads into a lent buffer only after them.
//      With b, the sends use the registered slots (IORING_RECVSEND_FIXED_BUF)
// The read size is SZ, 16 KB unless built with -DSZ=65536.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <signal.h>

#ifndef SZ
#define SZ 16384
#endif
#ifndef SQCPU
#define SQCPU 4
#endif
#define ARENA (8 << 20)
#define MAXC 2048
#define NB 512
enum { ACC = 1, RCV, SND };
static int ring_fd, enter_fd;
static unsigned *sq_head, *sq_tail, sq_mask, *cq_head, *cq_tail, cq_mask, ltail, enter_flags;
static struct io_uring_sqe *sqes;
static struct io_uring_cqe *cqes;
static int F, R, M, C, E, Q, B, Z, nslot;
static char *arena;
struct conn { int sending, closed; int fd; char *buf; char *drv; int len, off, slot, cur, waitrecv, lent[2]; char *alt; int altslot; int q[NB]; int qh, qt; int armed; };
static struct conn conns[MAXC];
static char *bufs; static struct io_uring_buf_ring *br; static unsigned br_tail;
static char *pool[4096]; static int npool; static int starved[MAXC*4], nstarved;

static struct io_uring_sqe *sqe(void) {
    if (ltail - __atomic_load_n(sq_head, __ATOMIC_ACQUIRE) >= 4096) abort();
    struct io_uring_sqe *s = &sqes[ltail++ & sq_mask];
    memset(s, 0, sizeof *s);
    return s;
}
static uint64_t ud(int kind, int c, int extra) { return (uint64_t)kind << 56 | (uint64_t)extra << 32 | (unsigned)c; }
static void setfd(struct io_uring_sqe *s, int c) { if (F && c >= 0) { s->fd = c; s->flags |= IOSQE_FIXED_FILE; } else s->fd = conns[c].fd; }
static void recv_(int c) {
    struct io_uring_sqe *s = sqe(); s->opcode = IORING_OP_RECV; setfd(s, c);
    if (M) { s->flags |= IOSQE_BUFFER_SELECT; s->buf_group = 0; s->ioprio = IORING_RECV_MULTISHOT; conns[c].armed = 1; }
    else {
        char *dst = conns[c].buf;
        if (C) { dst = npool ? pool[--npool] : malloc(SZ); conns[c].drv = dst; }
        s->addr = (uintptr_t)dst; s->len = SZ;
        if (B) { s->opcode = IORING_OP_READ_FIXED; s->buf_index = conns[c].slot; }
    }
    s->user_data = ud(RCV, c, 0);
}
static void send_(int c, char *p, int len) {
    struct io_uring_sqe *s = sqe(); s->opcode = IORING_OP_SEND; setfd(s, c); s->msg_flags = MSG_NOSIGNAL;
    if (C && !M) { char *d = npool ? pool[--npool] : malloc(SZ); memcpy(d, p, len); conns[c].drv = d; p = d; }
    s->addr = (uintptr_t)p; s->len = len; s->user_data = ud(SND, c, conns[c].cur);
    if (B && !Z) { s->opcode = IORING_OP_WRITE_FIXED; s->msg_flags = 0; s->buf_index = conns[c].slot; }
    if (Z) { s->opcode = IORING_OP_SEND_ZC; conns[c].lent[conns[c].cur]++; if (B) { s->ioprio = IORING_RECVSEND_FIXED_BUF; s->buf_index = conns[c].slot; } }
}
static void give(int bid) {
    struct io_uring_buf *b = &br->bufs[br_tail & (NB - 1)];
    b->addr = (uintptr_t)(bufs + (size_t)bid * SZ); b->len = SZ; b->bid = bid;
    br_tail++; __atomic_store_n(&br->tail, br_tail, __ATOMIC_RELEASE);
}
static unsigned long nrecv, nbytes, nobufs;
static void give(int bid);
static void drain(int c) { struct conn *k = &conns[c]; while (k->qh != k->qt) give(k->q[k->qh++ % NB] & 0xffff); }
static void close_(int c) { if (conns[c].fd < 0) return; close(conns[c].fd); conns[c].fd = -1; conns[c].closed = 1; if (M && !conns[c].sending) drain(c); }
// multishot: send the head of c's queue
static void msend(int c) { struct conn *k = &conns[c]; k->sending = 0; if (k->qh == k->qt || k->fd < 0) return; k->sending = 1; int bid = k->q[k->qh % NB] & 0xffff, n = k->q[k->qh % NB] >> 16; send_(c, bufs + (size_t)bid * SZ + k->off, n - k->off); }

static void onterm(int x) { (void)x; if (nrecv) fprintf(stderr, "recvs %lu mean %lu nobufs %lu\n", nrecv, nbytes / nrecv, nobufs); _exit(0); }
int main(int argc, char **argv) {
    signal(SIGTERM, onterm);
    int port = atoi(argv[1]); const char *fl = argc > 2 ? argv[2] : "";
    F = !!strchr(fl, 'f'); R = !!strchr(fl, 'r'); M = !!strchr(fl, 'm'); C = !!strchr(fl, 'c'); E = !!strchr(fl, 'e') || !!strchr(fl, 'q'); Q = !!strchr(fl, 'q');
    B = !!strchr(fl, 'b'); Z = !!strchr(fl, 'z');
    struct io_uring_params p = {0};
    p.flags = IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQSIZE;
    if (strchr(fl, 'p')) p.flags = IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_CQSIZE | IORING_SETUP_SQPOLL | IORING_SETUP_SQ_AFF, p.sq_thread_cpu = SQCPU, p.sq_thread_idle = 1000;
    if (strchr(fl, 'n')) p.flags |= IORING_SETUP_NO_SQARRAY;
    p.cq_entries = 8192;
    ring_fd = syscall(__NR_io_uring_setup, 4096, &p);
    if (ring_fd < 0) { perror("setup"); return 1; }
    size_t ssz = p.sq_off.array + p.sq_entries * 4, csz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    char *ring = mmap(0, ssz > csz ? ssz : csz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_SQ_RING);
    sqes = mmap(0, p.sq_entries * sizeof *sqes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_SQES);
    sq_head = (void *)(ring + p.sq_off.head); sq_tail = (void *)(ring + p.sq_off.tail); sq_mask = *(unsigned *)(ring + p.sq_off.ring_mask);
    if (!strchr(fl, 'n')) { unsigned *arr = (void *)(ring + p.sq_off.array); for (unsigned i = 0; i < p.sq_entries; i++) arr[i] = i; }
    cq_head = (void *)(ring + p.cq_off.head); cq_tail = (void *)(ring + p.cq_off.tail); cq_mask = *(unsigned *)(ring + p.cq_off.ring_mask);
    cqes = (void *)(ring + p.cq_off.cqes);
    enter_fd = ring_fd; enter_flags = IORING_ENTER_GETEVENTS | (strchr(fl, 'p') ? IORING_ENTER_SQ_WAKEUP : 0);
    if (R) {
        struct io_uring_rsrc_update u = {.offset = -1U, .data = ring_fd};
        if (syscall(__NR_io_uring_register, ring_fd, IORING_REGISTER_RING_FDS, &u, 1) != 1) { perror("ringfd"); return 1; }
        enter_fd = u.offset; enter_flags |= IORING_ENTER_REGISTERED_RING;
    }
    if (F) {
        struct io_uring_rsrc_register rr = {.nr = MAXC, .flags = IORING_RSRC_REGISTER_SPARSE};
        if (syscall(__NR_io_uring_register, ring_fd, IORING_REGISTER_FILES2, &rr, sizeof rr) < 0) { perror("files"); return 1; }
    }
    if (B) {
        int n = ARENA / SZ; struct iovec iov[ARENA / 4096];
        arena = aligned_alloc(4096, ARENA);
        for (int i = 0; i < n; i++) iov[i] = (struct iovec){arena + (size_t)i * SZ, SZ};
        if (syscall(__NR_io_uring_register, ring_fd, IORING_REGISTER_BUFFERS, iov, n) < 0) { perror("buffers"); return 1; }
    }
    if (M) {
        bufs = aligned_alloc(4096, (size_t)NB * SZ);
        br = mmap(0, NB * sizeof(struct io_uring_buf), PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        struct io_uring_buf_reg reg = {.ring_addr = (uintptr_t)br, .ring_entries = NB, .bgid = 0};
        if (syscall(__NR_io_uring_register, ring_fd, IORING_REGISTER_PBUF_RING, &reg, 1) < 0) { perror("pbuf"); return 1; }
        for (int i = 0; i < NB; i++) give(i);
    }
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, 4); setsockopt(ls, SOL_SOCKET, SO_REUSEPORT, &one, 4);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(0x7f000001)};
    if (bind(ls, (void *)&a, sizeof a) || listen(ls, 1024)) { perror("listen"); return 1; }
    for (int i = 0; i < MAXC; i++) conns[i].fd = -1;
    struct io_uring_sqe *s = sqe(); s->opcode = IORING_OP_ACCEPT; s->fd = ls; s->ioprio = IORING_ACCEPT_MULTISHOT; s->user_data = ud(ACC, 0, 0);
    for (;;) {
        unsigned pending = ltail - *sq_head;
        __atomic_store_n(sq_tail, ltail, __ATOMIC_RELEASE);
        int r = syscall(__NR_io_uring_enter, enter_fd, pending, 1, enter_flags, NULL, 0);
        if (r < 0 && errno != EINTR && errno != EBUSY) { perror("enter"); return 1; }
        unsigned h = *cq_head, t = __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE);
        static struct io_uring_cqe stack[1 << 16]; int sp = 0;
        for (; h != t; h++) stack[sp++] = cqes[h & cq_mask];
        __atomic_store_n(cq_head, h, __ATOMIC_RELEASE);
        // LIFO: the newest first (only matters with E); without E, FIFO order is kept by reversing.
        if (!E) for (int i = 0; i < sp / 2; i++) { struct io_uring_cqe x = stack[i]; stack[i] = stack[sp - 1 - i]; stack[sp - 1 - i] = x; }
        while (sp) {
            struct io_uring_cqe *e = &stack[--sp];
            do {
                        int kind = e->user_data >> 56, c = (int)(uint32_t)e->user_data, res = e->res;
            if (kind == ACC) {
                if (res >= 0 && res < MAXC) {
                    conns[res].fd = res; if (!conns[res].buf) for (int i = 0; i < 1 + Z; i++) { if (B && nslot == ARENA / SZ) abort(); conns[res].altslot = conns[res].slot; conns[res].alt = conns[res].buf; conns[res].slot = nslot; conns[res].buf = B ? arena + (size_t)nslot++ * SZ : malloc(SZ); } conns[res].qh = conns[res].qt = 0; conns[res].off = 0; conns[res].sending = 0; conns[res].closed = 0;
                    if (F) { int fd = res; struct io_uring_rsrc_update2 u = {.offset = res, .data = (uintptr_t)&fd, .nr = 1}; syscall(__NR_io_uring_register, ring_fd, IORING_REGISTER_FILES_UPDATE2, &u, sizeof u); }
                    recv_(res);
                }
                continue;
            }
            struct conn *k = &conns[c];
            if (kind == RCV) {
                if (M) {
                    if (res > 0) { nrecv++; nbytes += res;
                        int bid = e->flags >> IORING_CQE_BUFFER_SHIFT, was = k->qh != k->qt;
                        k->q[k->qt++ % NB] = res << 16 | bid;
                        if (!was) { k->off = 0; msend(c); }
                    }
                    if (!(e->flags & IORING_CQE_F_MORE)) { k->armed = 0; if (res == -ENOBUFS) { nobufs++; starved[nstarved++] = c; } else if (res <= 0) close_(c); }
                    continue;
                }
                if (res <= 0) { close_(c); continue; }
                nrecv++; nbytes += res;
                if (C) { memcpy(k->buf, k->drv, res); pool[npool++] = k->drv; }
                k->len = res; k->off = 0; send_(c, k->buf, res);
                continue;
            }
            // SND. Zero-copy: a notification, or a result with no notification to follow, gives
            // its buffer back; a read waiting for that buffer goes now.
            if (Z && (e->flags & IORING_CQE_F_NOTIF || !(e->flags & IORING_CQE_F_MORE))) {
                k->lent[(e->user_data >> 32) & 0xffffff]--;
                if (k->waitrecv && !k->lent[k->cur] && k->fd >= 0) { k->waitrecv = 0; recv_(c); }
                if (e->flags & IORING_CQE_F_NOTIF) continue;
            }
            if (res <= 0) { if (C && !M) pool[npool++] = k->drv; if (M) { k->sending = 0; close_(c); drain(c); } continue; }
            if (M) {
                int n = k->q[k->qh % NB] >> 16, bid = k->q[k->qh % NB] & 0xffff;
                k->off += res;
                if (k->off >= n) { give(bid); k->qh++; k->off = 0; }
                msend(c);
                continue;
            }
            if (C) pool[npool++] = k->drv;
            k->off += res;
            if (k->off < k->len) { send_(c, k->buf + k->off, k->len - k->off); continue; }
            if (Z) { char *t = k->buf; k->buf = k->alt; k->alt = t; int u = k->slot; k->slot = k->altslot; k->altslot = u; k->cur ^= 1; }
            if (Z && k->lent[k->cur]) k->waitrecv = 1; else recv_(c);
                    } while (0);
            if (E && ltail != *sq_head) {
                __atomic_store_n(sq_tail, ltail, __ATOMIC_RELEASE);
                syscall(__NR_io_uring_enter, enter_fd, ltail - *sq_head, 0, enter_flags, NULL, 0);
                h = *cq_head; t = __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE);
                int base = sp; for (; h != t; h++) stack[sp++] = cqes[h & cq_mask];
                __atomic_store_n(cq_head, h, __ATOMIC_RELEASE);
                if (Q) { int n = sp - base; struct io_uring_cqe tmp[64]; if (n > 64) abort(); memcpy(tmp, stack + base, n * sizeof *tmp); memmove(stack + n, stack, base * sizeof *tmp); for (int i = 0; i < n; i++) stack[i] = tmp[n - 1 - i]; base = sp; }
                for (int i = 0; i < (sp - base) / 2; i++) { struct io_uring_cqe x = stack[base + i]; stack[base + i] = stack[sp - 1 - i]; stack[sp - 1 - i] = x; }
            }
        }
        while (M && nstarved) { int c = starved[--nstarved]; if (conns[c].fd >= 0) recv_(c); }
        if (M && getenv("STATS") && (nrecv & 0xffff) == 0 && nrecv) { fprintf(stderr, "recvs %lu mean %lu nobufs %lu\n", nrecv, nbytes / nrecv, nobufs); nrecv++; }
    }
}
