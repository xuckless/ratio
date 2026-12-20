// epoll backend of the ratio driver ABI (driver.h), for Linux where io_uring is missing or
// refused (Docker's default seccomp profile, kernel.io_uring_disabled). common.c keeps the
// handles, held data and push's checks; this file is kqueue.c's model on epoll (CONTRACT.md
// §14, "epoll"):
//
// - wait starts each queued op in push order by trying its syscall at once, into or from the
//   driver's own buffer. One that would block joins its fd's list of readers or writers, and
//   is tried again when the fd fires. The fd is armed EPOLLONESHOT for what its lists wait
//   for, and armed again after it fires while they are not empty.
// - TIMEOUT is a deadline in a list; the earliest bounds epoll_pwait2. notify is an eventfd
//   in the epoll set: the epoll fd and the eventfd are the driver's own fds.
// - A completed op queues its completion here, which reap hands out.
//
// The bottom of the file picks the process's backend at its first open: io_uring, else epoll
// (RATIO_BACKEND forces one). One library, one ABI; uring.c names its hooks uring_* on Linux.

#define _GNU_SOURCE
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <linux/time_types.h>

// epoll_pwait2's number, the same on every architecture, for headers older than it.
#ifndef SYS_epoll_pwait2
#define SYS_epoll_pwait2 441
#endif

// What an op waits for when its first try would block: its fd readable or writable. A
// TIMEOUT, and a Unix CONNECT to a full backlog, wait for a deadline instead. Ops without a
// row never wait.
enum waits { NEVER, READING, WRITING };
static const enum waits WAITS[RATIO_OPCODES] = {
    [RATIO_READ] = READING,
    [RATIO_WRITE] = WRITING,
    [RATIO_CONNECT] = WRITING,
    [RATIO_RECV] = READING,
    [RATIO_SEND] = WRITING,
    [RATIO_READABLE] = READING,
    [RATIO_SENDTO] = WRITING,
    [RATIO_RECVFROM] = READING,
    [RATIO_SEND_ZC] = WRITING,
    [RATIO_RECV_DGRAM] = READING,
    [RATIO_SENDMSG] = WRITING,
    [RATIO_RECVMSG] = READING,
};
// Datagram ops, whose neighbours on one fd and side go to the kernel together: consecutive
// sends in one sendmmsg, receives in one recvmmsg, up to BATCH (CONTRACT.md §14, "epoll").
static const int MMSG[RATIO_OPCODES] = {
    [RATIO_SENDTO] = 1, [RATIO_RECVFROM] = 1, [RATIO_RECV_DGRAM] = 1, [RATIO_SENDMSG] = 1, [RATIO_RECVMSG] = 1,
};
#define BATCH 64
// The events that wake each list of an fd, readers [0] and writers [1]: an error or a
// hang-up wakes both, so their ops see it.
static const uint32_t WAKES[2] = {EPOLLIN | EPOLLERR | EPOLLHUP, EPOLLOUT | EPOLLERR | EPOLLHUP};

// The most entries open takes, as io_uring's.
#define MAX_ENTRIES 32768
// Events taken per epoll_wait.
#define EVENTS 64
// Ops wait only on fds below this, as the driver's own fds are (common.c); one above
// completes with -EBADF.
#define WATCH_FDS (1u << 20)
// No op: ends a list.
#define NONE UINT32_MAX
// attempt's result for an op that would block.
#define WAIT INT32_MIN
// The epoll key of the notify eventfd; every other key is an fd.
#define WAKE UINT64_MAX
// How often a Unix CONNECT to a full backlog tries again: nothing it can wait on says when
// the listener has room.
#define BACKLOG_RETRY_NS 1000000

// One op's lifecycle: pushed, started and waiting on its fd's list or on a deadline, and
// FREE again once it completed.
enum phase { FREE, QUEUED, WATCHING, TIMING };

struct op {
    uint64_t user;
    uint64_t arg;      // READ, WRITE: the file position; CANCEL: the target's user; OPENAT: the mode;
                       // FTRUNCATE: the length
    uint64_t flags;    // OPENAT: RATIO_O_*; FSYNC: RATIO_FSYNC_DATA (op->len)
    uint64_t deadline; // TIMING: when it is due, on ratio_clock_ns; a CONNECT: 0 unless retrying
    uint8_t *bytes;    // the op's held data, or NULL
    size_t len;
    int32_t fd;
    uint32_t opcode;
    uint32_t next;      // the next op in its fd's list, or in the free list
    uint32_t slot;      // TIMING: its place in the driver's timing list
    uint32_t msg_flags; // RECVFROM, RECV_DGRAM, RECVMSG: RATIO_MSG_TRUNC; SEND_ZC: RATIO_MSG_COPIED
    enum phase phase;
};

// The ops waiting on one side of an fd, oldest first.
struct watch {
    uint32_t head, tail;
};

// This driver's registration of an fd number in its epoll set: none it knows of (UNSEEN:
// arming ADDs), in the set but not known to be armed (IDLE: arming MODs), or armed one-shot
// for `armed` events (ARMED).
enum reg { UNSEEN, IDLE, ARMED };

struct fd_watch {
    struct watch side[2]; // readers, writers
    uint32_t armed;
    enum reg reg;
};

struct ratio_driver {
    struct shared shared; // fds: the epoll fd, the notify eventfd
    uint32_t entries;
    // Pushed ops not yet started, in push order.
    uint32_t *queue;
    uint32_t queued;
    // Op records, and the free ones' list. `live`: those not FREE.
    struct op *ops;
    uint32_t ops_cap, free, live;
    // The TIMING ops, unordered; as long as `ops`, so a timer always fits.
    uint32_t *timing;
    uint32_t timers;
    // By fd: the ops waiting on it and its registration.
    struct fd_watch *watches;
    uint32_t watches_cap;
    // Completions ready to reap, from done[done_head]; flags bit 0 marks an op with data's own,
    // the bits above its RATIO_MSG_* flags.
    // There is always room for one per live op, so finishing never fails.
    struct ratio_done *done;
    size_t done_head, done_len, done_cap;
    struct epoll_event events[EVENTS];
    // Whether the kernel has epoll_pwait2 (5.11), with its nanosecond timeout; else
    // epoll_wait's milliseconds, rounded up.
    int pwait2;
    // A notify arrived and hasn't yet ended a wait.
    int woken;
};

static int32_t cancel(struct ratio_driver *d, uint64_t user);
static void ready(struct ratio_driver *d, uint32_t fd, uint32_t events, int32_t failed);

static int ep(const struct ratio_driver *d) {
    return d->shared.fds[0];
}

// Queues the op's completion and frees its record.
static void finish(struct ratio_driver *d, uint32_t i, int32_t result) {
    struct op *o = &d->ops[i];
    d->done[d->done_len++] = (struct ratio_done){.user = o->user, .result = result, .flags = (o->bytes != NULL) | o->msg_flags << 1};
    o->phase = FREE;
    o->next = d->free;
    d->free = i;
    d->live--;
}

// Takes op i out of its fd's list.
static void drop(struct ratio_driver *d, struct watch *w, uint32_t i) {
    uint32_t *link = &w->head, prev = NONE;
    while (*link != i) {
        prev = *link;
        link = &d->ops[*link].next;
    }
    *link = d->ops[i].next;
    if (w->tail == i) w->tail = prev;
}

// Puts op i, whose deadline is set, in the timing list; untime takes it out.
static void time_op(struct ratio_driver *d, uint32_t i) {
    d->ops[i].phase = TIMING;
    d->ops[i].slot = d->timers;
    d->timing[d->timers++] = i;
}

static void untime(struct ratio_driver *d, uint32_t i) {
    uint32_t k = d->ops[i].slot;
    d->timing[k] = d->timing[--d->timers];
    d->ops[d->timing[k]].slot = k;
}

// Arms fd one-shot for what its lists wait for, unless it is armed for that already.
static void arm(struct ratio_driver *d, uint32_t fd) {
    struct fd_watch *f = &d->watches[fd];
    uint32_t want = (f->side[0].head != NONE ? EPOLLIN : 0) | (f->side[1].head != NONE ? EPOLLOUT : 0);
    if (!want || (f->reg == ARMED && (f->armed & want) == want)) return;
    struct epoll_event ev = {.events = want | EPOLLONESHOT, .data.u64 = fd};
    int add = f->reg == UNSEEN;
    int r = epoll_ctl(ep(d), add ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, (int)fd, &ev);
    // The number may name another file than this driver thinks: the registration went with
    // a file closed some other way (MOD: ENOENT), or a file it never saw is in the set (ADD:
    // EEXIST).
    if (r < 0 && errno == (add ? EEXIST : ENOENT)) r = epoll_ctl(ep(d), add ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, (int)fd, &ev);
    if (r < 0) {
        // epoll refuses an fd that is always ready (EPERM: a regular file, a directory): its
        // ops are tried as if it fired. Any that would still block, or wait on an fd epoll
        // can't watch for another reason, fails with the error.
        int err = errno;
        ready(d, fd, err == EPERM ? EPOLLIN | EPOLLOUT : 0, error_of(err));
        return;
    }
    f->reg = ARMED;
    f->armed = want;
}

// Makes op i, whose try would block, wait on its fd's list.
static void watch(struct ratio_driver *d, uint32_t i) {
    struct op *o = &d->ops[i];
    if (o->fd < 0 || (uint32_t)o->fd >= WATCH_FDS) {
        finish(d, i, -RATIO_EBADF);
        return;
    }
    if ((uint32_t)o->fd >= d->watches_cap) {
        uint32_t cap = d->watches_cap ? d->watches_cap : 64;
        while (cap <= (uint32_t)o->fd) cap *= 2;
        struct fd_watch *grown = realloc(d->watches, cap * sizeof *grown);
        if (!grown) {
            finish(d, i, -RATIO_ENOMEM);
            return;
        }
        for (uint32_t fd = d->watches_cap; fd < cap; fd++) grown[fd] = (struct fd_watch){.side = {{NONE, NONE}, {NONE, NONE}}};
        d->watches = grown;
        d->watches_cap = cap;
    }
    struct fd_watch *f = &d->watches[o->fd];
    struct watch *w = &f->side[WAITS[o->opcode] == WRITING];
    // An fd nobody waits on may have been closed since it was armed, and its number reused:
    // the registration went with the file, so it registers again (driver_test's reused_fd).
    if (f->side[0].head == NONE && f->side[1].head == NONE && f->reg == ARMED) f->reg = IDLE;
    o->phase = WATCHING;
    o->next = NONE;
    if (w->tail == NONE) w->head = i;
    else d->ops[w->tail].next = i;
    w->tail = i;
    arm(d, (uint32_t)o->fd);
}

// Sets O_NONBLOCK on fd, which pipes and files need, having no per-call flag. It changes
// the open file for every holder (CONTRACT.md §14). 0, or -1 with errno.
static int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : flags & O_NONBLOCK ? 0 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// A syscall's count, WAIT if it would block, or its error.
static int32_t result(ssize_t n) {
    return n >= 0 ? (int32_t)n : errno == EAGAIN ? WAIT : error_of(errno);
}

// The msghdr of datagram op o over its held bytes: its head's sockaddr (none for a RECV_DGRAM,
// or a SENDMSG to the connected peer), its payload, and a SENDMSG's or RECVMSG's control messages.
static void msghdr_of(struct op *o, struct msghdr *m, struct iovec *iov) {
    uint32_t head = OPCODES[o->opcode].head;
    struct head *h = head ? (struct head *)o->bytes : NULL;
    struct mhead *mh = head == sizeof *mh ? (struct mhead *)o->bytes : NULL;
    *iov = (struct iovec){o->bytes + head, o->len};
    *m = (struct msghdr){.msg_name = h && h->addr_len ? h->addr : NULL, .msg_namelen = h ? (socklen_t)h->addr_len : 0, .msg_iov = iov, .msg_iovlen = 1,
                         .msg_control = mh && mh->control_len ? mh->control : NULL, .msg_controllen = mh ? mh->control_len : 0};
}

// What a datagram op's call wrote back once it moved `n` >= 0 bytes, kept for reap and take_msg:
// the sender's length and the control messages in its head, the truncation with the op. A send's
// msghdr comes back as it went.
static void received(struct op *o, const struct msghdr *m) {
    uint32_t head = OPCODES[o->opcode].head;
    o->msg_flags = m->msg_flags & MSG_TRUNC ? RATIO_MSG_TRUNC : 0;
    if (head) ((struct head *)o->bytes)->addr_len = (int32_t)m->msg_namelen;
    if (head == sizeof(struct mhead)) ((struct mhead *)o->bytes)->control_len = (uint32_t)m->msg_controllen;
}

// Tries op i: its first try at start (events 0), or again once its fd fired with `events`
// or its deadline passed (EPOLLOUT). Gives its result, or WAIT. One arm per opcode.
static int32_t attempt(struct ratio_driver *d, uint32_t i, uint32_t events) {
    struct op *o = &d->ops[i];
    switch (o->opcode) {
    case RATIO_NOP:
        return 0;
    case RATIO_READ: {
        if (!events && nonblocking(o->fd) < 0) return error_of(errno);
        ssize_t n = o->arg == UINT64_MAX ? read(o->fd, o->bytes, o->len) : pread(o->fd, o->bytes, o->len, (off_t)o->arg);
        // A pipe or socket has no position: io_uring ignores it there, and so does this.
        if (n < 0 && errno == ESPIPE) n = read(o->fd, o->bytes, o->len);
        return result(n);
    }
    case RATIO_WRITE: {
        if (!events && nonblocking(o->fd) < 0) return error_of(errno);
        ssize_t n = o->arg == UINT64_MAX ? write(o->fd, o->bytes, o->len) : pwrite(o->fd, o->bytes, o->len, (off_t)o->arg);
        if (n < 0 && errno == ESPIPE) n = write(o->fd, o->bytes, o->len);
        return result(n);
    }
    case RATIO_ACCEPT: {
        // ACCEPT never waits: a blocking listener is made non-blocking. Linux's accept4 gives
        // the new fd no O_NONBLOCK of the listener's.
        if (nonblocking(o->fd) < 0) return error_of(errno);
        int fd = accept4(o->fd, NULL, NULL, SOCK_CLOEXEC);
        return fd < 0 ? error_of(errno) : fd;
    }
    case RATIO_CONNECT: {
        // A handshake in progress ended once the fd turned writable: SO_ERROR says how.
        if (events && !o->deadline) {
            int err = 0;
            socklen_t len = sizeof err;
            if (getsockopt(o->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) err = errno;
            return err ? error_of(err) : 0;
        }
        // Non-blocking for the connect alone: the socket keeps the caller's flags.
        int flags = fcntl(o->fd, F_GETFL);
        if (flags < 0) return error_of(errno);
        fcntl(o->fd, F_SETFL, flags | O_NONBLOCK);
        int r = connect(o->fd, (const struct sockaddr *)o->bytes, (socklen_t)o->len), err = errno;
        fcntl(o->fd, F_SETFL, flags);
        // A Unix listener's full backlog (EAGAIN) leaves the socket unconnected, and writable
        // at once: it tries again after a while, where io_uring's connect would block in a
        // kernel worker until the listener accepts.
        o->deadline = r < 0 && err == EAGAIN ? ratio_clock_ns() + BACKLOG_RETRY_NS : 0;
        return r == 0 ? 0 : err == EINPROGRESS || err == EAGAIN ? WAIT : error_of(err);
    }
    case RATIO_RECV:
        return result(recv(o->fd, o->bytes, o->len, MSG_DONTWAIT));
    // SEND_ZC is SEND: a readiness API has no zero-copy send to wait on (MSG_ZEROCOPY's
    // notifications come on the error queue), so every one is sent from a copy.
    case RATIO_SEND_ZC:
        o->msg_flags = RATIO_MSG_COPIED;
        return result(send(o->fd, o->bytes, o->len, MSG_DONTWAIT | MSG_NOSIGNAL));
    case RATIO_SEND:
        return result(send(o->fd, o->bytes, o->len, MSG_DONTWAIT | MSG_NOSIGNAL));
    case RATIO_SENDTO:
    case RATIO_SENDMSG: {
        struct msghdr m;
        struct iovec iov;
        msghdr_of(o, &m, &iov);
        return result(sendmsg(o->fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL));
    }
    // One datagram: a RECVFROM's sender, a RECVMSG's control messages and either's truncation go
    // to the op at once, since the call is done here. A RECV_DGRAM asks for no sender.
    case RATIO_RECVFROM:
    case RATIO_RECV_DGRAM:
    case RATIO_RECVMSG: {
        struct msghdr m;
        struct iovec iov;
        msghdr_of(o, &m, &iov);
        ssize_t n = recvmsg(o->fd, &m, MSG_DONTWAIT);
        if (n >= 0) received(o, &m);
        return result(n);
    }
    case RATIO_CLOSE: {
        // Only EBADF leaves no fd closed: after EINTR or EIO the number is gone too.
        int err = close(o->fd) < 0 ? errno : 0;
        if (err == EBADF) return -RATIO_EBADF;
        // epoll dropped the fd with its file: its ops would wait forever, or run on whatever
        // file reuses the number. They are cut off, as io_uring cancels (CONTRACT.md §10),
        // and a CONNECT retrying on a deadline too.
        if ((uint32_t)o->fd < d->watches_cap) {
            struct fd_watch *f = &d->watches[o->fd];
            for (int side = 0; side < 2; side++) {
                for (uint32_t k = f->side[side].head; k != NONE; k = f->side[side].head) {
                    drop(d, &f->side[side], k);
                    finish(d, k, -RATIO_ECANCELED);
                }
            }
            f->reg = UNSEEN;
        }
        for (uint32_t k = 0; k < d->timers;) {
            uint32_t t = d->timing[k];
            if (d->ops[t].opcode != RATIO_CONNECT || d->ops[t].fd != o->fd) {
                k++;
                continue;
            }
            untime(d, t);
            finish(d, t, -RATIO_ECANCELED);
        }
        return err ? error_of(err) : 0;
    }
    case RATIO_TIMEOUT: {
        if (events) return -RATIO_ETIME;
        int64_t t[2];
        memcpy(t, o->bytes, sizeof t);
        if (t[0] < 0 || t[1] < 0) return -RATIO_EINVAL;
        uint64_t ns = t[0] > (INT64_MAX - t[1]) / 1000000000 ? INT64_MAX : (uint64_t)(t[0] * 1000000000 + t[1]);
        o->deadline = ratio_clock_ns() + ns;
        return WAIT;
    }
    case RATIO_CANCEL:
        return cancel(d, o->arg);
    // A file is always ready, and epoll has no file ops: the blocking call, here (THROUGHPUT_NERFS.md).
    case RATIO_OPENAT:
    case RATIO_FSYNC:
    case RATIO_STATX:
    case RATIO_FTRUNCATE:
        return file_op(o->opcode, o->fd, o->bytes, o->flags, o->arg);
    // Ready to read, or hung up or failed, as io_uring's poll reports it: POLLIN, POLLHUP,
    // POLLERR are EPOLLIN, EPOLLHUP, EPOLLERR.
    case RATIO_READABLE:
        return events & WAKES[0] ? (int32_t)(events & WAKES[0]) : WAIT;
    }
    return -RATIO_EINVAL;
}

// Tries ops run[0..n), one op or up to BATCH datagram ops of one fd and side, with `events` as
// attempt has them, into results[]: attempt's for one; else one sendmmsg or recvmmsg. Of the ops
// it didn't reach, the first gets its error if it moved none, or else a send is tried alone (to
// give the error that stopped it), and the rest wait: the socket is full, or has no more.
static void attempt_run(struct ratio_driver *d, const uint32_t *run, uint32_t n, uint32_t events, int32_t *results) {
    if (n == 1) {
        results[0] = attempt(d, run[0], events);
        return;
    }
    struct mmsghdr v[BATCH];
    struct iovec iov[BATCH];
    for (uint32_t k = 0; k < n; k++) {
        msghdr_of(&d->ops[run[k]], &v[k].msg_hdr, &iov[k]);
        v[k].msg_len = 0;
    }
    int sends = WAITS[d->ops[run[0]].opcode] == WRITING, fd = d->ops[run[0]].fd;
    int done = sends ? sendmmsg(fd, v, n, MSG_DONTWAIT | MSG_NOSIGNAL) : recvmmsg(fd, v, n, MSG_DONTWAIT, NULL);
    int32_t failed = done < 0 ? result(-1) : WAIT;
    uint32_t stop = done < 0 ? 0 : (uint32_t)done;
    for (uint32_t k = 0; k < n; k++) {
        if (k < stop && !sends) received(&d->ops[run[k]], &v[k].msg_hdr);
        results[k] = k < stop ? (int32_t)v[k].msg_len : k > stop ? WAIT : done < 0 ? failed : sends ? attempt(d, run[k], events) : WAIT;
    }
}

// CANCEL: the op with data under `user` if one holds it, else the first in flight with
// `user`, as io_uring finds its target (CONTRACT.md §10). Nothing here is ever running,
// so the result is 0 or -ENOENT, never -EALREADY.
static int32_t cancel(struct ratio_driver *d, uint64_t user) {
    struct shared *s = &d->shared;
    uint32_t slot = (uint32_t)user, found = NONE;
    if (slot < s->held_cap && s->held[slot].bytes && s->held[slot].user == user) {
        struct op *o = &d->ops[s->held[slot].op];
        if ((o->phase == WATCHING || o->phase == TIMING) && o->bytes == s->held[slot].bytes) found = s->held[slot].op;
    } else {
        for (uint32_t i = 0; i < d->ops_cap && found == NONE; i++) {
            if ((d->ops[i].phase == WATCHING || d->ops[i].phase == TIMING) && d->ops[i].user == user) found = i;
        }
    }
    if (found == NONE) return -RATIO_ENOENT;
    struct op *o = &d->ops[found];
    if (o->phase == TIMING) untime(d, found);
    else drop(d, &d->watches[o->fd].side[WAITS[o->opcode] == WRITING], found);
    finish(d, found, -RATIO_ECANCELED);
    return 0;
}

// fd fired with `events` (one-shot: it is disarmed now), or arming it failed with `failed`:
// the ops of each list its events wake are tried again, those done leave it, and the fd is
// armed again for the rest.
static void ready(struct ratio_driver *d, uint32_t fd, uint32_t events, int32_t failed) {
    struct fd_watch *f = &d->watches[fd];
    f->reg = IDLE;
    for (int side = 0; side < 2; side++) {
        if (!failed && !(events & WAKES[side])) continue;
        struct watch *w = &f->side[side];
        // Each round, one op, or a run of datagram ops that go to the kernel together.
        for (uint32_t i = w->head, next; i != NONE; i = next) {
            uint32_t run[BATCH], n = 0;
            int32_t results[BATCH];
            for (next = i; next != NONE && n < BATCH && (n == 0 || (MMSG[d->ops[i].opcode] && MMSG[d->ops[next].opcode])); next = d->ops[next].next) run[n++] = next;
            if (events) attempt_run(d, run, n, events, results);
            for (uint32_t k = 0; k < n; k++) {
                int32_t r = events ? results[k] : WAIT;
                if (r == WAIT && failed) r = failed;
                if (r == WAIT) continue;
                drop(d, w, run[k]);
                finish(d, run[k], r);
            }
        }
    }
    arm(d, fd);
}

static void ep_close(struct shared *s) {
    struct ratio_driver *d = (struct ratio_driver *)s;
    for (int k = 0; k < 2; k++) {
        if (s->fds[k] >= 0) close(s->fds[k]);
    }
    free(d->queue);
    free(d->ops);
    free(d->timing);
    free(d->watches);
    free(d->done);
    free(d);
}

static struct shared *ep_open(uint32_t entries, int *err) {
    if (entries == 0 || entries > MAX_ENTRIES) {
        *err = -RATIO_EINVAL;
        return NULL;
    }
    struct ratio_driver *d = calloc(1, sizeof *d);
    uint32_t *queue = malloc(entries * sizeof *queue);
    if (!d || !queue) {
        free(d);
        free(queue);
        *err = -RATIO_ENOMEM;
        return NULL;
    }
    d->queue = queue;
    d->entries = entries;
    d->free = NONE;
    d->shared.fds[0] = epoll_create1(EPOLL_CLOEXEC);
    int failed = d->shared.fds[0] < 0 ? errno : 0;
    d->shared.fds[1] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    failed = failed ? failed : d->shared.fds[1] < 0 ? errno : 0;
    struct epoll_event wake = {.events = EPOLLIN, .data.u64 = WAKE};
    if (failed || epoll_ctl(ep(d), EPOLL_CTL_ADD, d->shared.fds[1], &wake) < 0) {
        *err = error_of(failed ? failed : errno);
        ep_close(&d->shared);
        return NULL;
    }
    struct __kernel_timespec zero = {0, 0};
    d->pwait2 = syscall(SYS_epoll_pwait2, ep(d), d->events, EVENTS, &zero, NULL, 0) >= 0;
    return &d->shared;
}

static int ep_notify(struct shared *s) {
    uint64_t one = 1;
    // EAGAIN means the counter is already near its top: a wake is pending anyway.
    return write(s->fds[1], &one, sizeof one) < 0 && errno != EAGAIN ? error_of(errno) : 0;
}

static int ep_room(struct shared *s, const struct ratio_op *op) {
    (void)op;
    struct ratio_driver *d = (struct ratio_driver *)s;
    if (d->queued == d->entries) return -RATIO_EBUSY;
    if (d->free == NONE) {
        uint32_t cap = d->ops_cap ? d->ops_cap * 2 : 64;
        uint32_t *timing = realloc(d->timing, cap * sizeof *timing);
        if (!timing) return -RATIO_ENOMEM;
        d->timing = timing;
        struct op *grown = realloc(d->ops, cap * sizeof *grown);
        if (!grown) return -RATIO_ENOMEM;
        for (uint32_t i = d->ops_cap; i < cap; i++) grown[i] = (struct op){.next = i + 1 < cap ? i + 1 : NONE};
        d->ops = grown;
        d->free = d->ops_cap;
        d->ops_cap = cap;
    }
    if (d->done_head && d->done_len + d->live + 1 > d->done_cap) {
        memmove(d->done, d->done + d->done_head, (d->done_len - d->done_head) * sizeof *d->done);
        d->done_len -= d->done_head;
        d->done_head = 0;
    }
    if (d->done_len + d->live + 1 > d->done_cap) {
        size_t cap = 2 * (d->done_len + d->live + 1);
        struct ratio_done *grown = realloc(d->done, cap * sizeof *grown);
        if (!grown) return -RATIO_ENOMEM;
        d->done = grown;
        d->done_cap = cap;
    }
    return 0;
}

static void ep_queue(struct shared *s, const struct ratio_op *op, struct held *held) {
    struct ratio_driver *d = (struct ratio_driver *)s;
    uint32_t i = d->free;
    struct op *o = &d->ops[i];
    d->free = o->next;
    *o = (struct op){
        .user = op->user,
        .arg = op->opcode == RATIO_CANCEL ? op->addr : op->offset,
        .flags = op->len,
        .bytes = held ? held->bytes : NULL,
        .len = held ? held->len : 0,
        .fd = op->fd,
        .opcode = op->opcode,
        .next = NONE,
        .phase = QUEUED,
    };
    if (held) held->op = i;
    d->queue[d->queued++] = i;
    d->live++;
}

static int ep_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t started = d->queued;
    // In push order: each op, or a run of datagram ops of one fd and side, together.
    for (uint32_t k = 0, n; k < started; k += n) {
        const struct op *first = &d->ops[d->queue[k]];
        for (n = 1; n < BATCH && k + n < started; n++) {
            const struct op *o = &d->ops[d->queue[k + n]];
            if (!MMSG[first->opcode] || !MMSG[o->opcode] || o->fd != first->fd || WAITS[o->opcode] != WAITS[first->opcode]) break;
        }
        int32_t results[BATCH];
        attempt_run(d, &d->queue[k], n, 0, results);
        for (uint32_t j = 0; j < n; j++) {
            uint32_t i = d->queue[k + j];
            if (results[j] != WAIT) finish(d, i, results[j]);
            else if (d->ops[i].deadline) time_op(d, i);
            else watch(d, i);
        }
    }
    d->queued = 0;
    // Block only while fewer than min_complete completions, a wake counting as one, are ready;
    // with one ready, only until min_usec from the start; with none, only until max_ns. The
    // first round polls even when it needn't block, to take what is ready.
    uint64_t start = ratio_clock_ns(), gather = start + (uint64_t)min_usec * 1000, now = start;
    uint64_t end = max_ns >= 0 && (uint64_t)max_ns < UINT64_MAX - start ? start + (uint64_t)max_ns : UINT64_MAX;
    for (int round = 0;; round++) {
        // Deadlines that passed: a TIMEOUT fires, a CONNECT tries again (and may wait anew).
        uint64_t next = UINT64_MAX;
        for (uint32_t k = 0; k < d->timers;) {
            uint32_t i = d->timing[k];
            if (d->ops[i].deadline > now) {
                next = d->ops[i].deadline < next ? d->ops[i].deadline : next;
                k++;
                continue;
            }
            untime(d, i);
            int32_t r = attempt(d, i, EPOLLOUT);
            if (r == WAIT && d->ops[i].deadline) time_op(d, i);
            else if (r == WAIT) watch(d, i);
            else finish(d, i, r);
        }
        size_t ready_now = d->done_len - d->done_head + (size_t)d->woken;
        uint64_t until = min_usec && ready_now && gather < end ? gather : end;
        int block = min_complete > ready_now && now < until;
        if (round && !block) break;
        uint64_t wake = next < until ? next : until, left = block ? wake - now : 0;
        int forever = block && wake == UINT64_MAX;
        struct __kernel_timespec span = {(long long)(left / 1000000000), (long long)(left % 1000000000)};
        uint64_t ms = (left + 999999) / 1000000;
        int n = d->pwait2 ? (int)syscall(SYS_epoll_pwait2, ep(d), d->events, EVENTS, forever ? NULL : &span, NULL, 0)
                          : epoll_wait(ep(d), d->events, EVENTS, forever ? -1 : ms > INT_MAX ? INT_MAX : (int)ms);
        if (n < 0) return error_of(errno);
        for (int k = 0; k < n; k++) {
            uint64_t key = d->events[k].data.u64, count;
            // A wake's read resets the eventfd, which would fire again at once (level-triggered);
            // it returns 8 or, with nothing to read, -1: either way a notify came.
            if (key == WAKE) d->woken = read(d->shared.fds[1], &count, sizeof count) != 0;
            else if (key < d->watches_cap) ready(d, (uint32_t)key, d->events[k].events, 0);
        }
        now = ratio_clock_ns();
    }
    // The wake ended this wait, or came with what did.
    if (min_complete) d->woken = 0;
    return (int)started;
}

static int ep_reap(int64_t handle, struct ratio_done *out, size_t cap) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    size_t n = 0;
    for (; d->done_head < d->done_len && n < cap && n < INT32_MAX; d->done_head++) {
        struct ratio_done done = d->done[d->done_head];
        if (done.flags & 1) reaped(&d->shared, done.user, done.result, done.flags >> 1);
        out[n++] = (struct ratio_done){.user = done.user, .result = done.result};
    }
    if (d->done_head == d->done_len) d->done_head = d->done_len = 0;
    return (int)n;
}

// ---- Linux: io_uring or epoll, behind one ABI ---------------------------------------------
// One library picks at run time, so one binary runs where io_uring is refused, and both
// backends run under the same proved runtime. The choice is the process's, made at its
// first open that settles it and kept: every driver has the same backend.

// uring.c's hooks, under the names it gives them on Linux.
struct shared *uring_open(uint32_t entries, int *err);
void uring_close(struct shared *d);
int uring_notify(struct shared *d);
int uring_room(struct shared *d, const struct ratio_op *op);
void uring_queue(struct shared *d, const struct ratio_op *op, struct held *held);
int uring_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);
int uring_reap(int64_t handle, struct ratio_done *out, size_t cap);

// The process's backend: none yet, io_uring, or epoll.
enum backend { UNCHOSEN, URING, EPOLL };

static const struct {
    const char *name; // RATIO_BACKEND's value that forces it
    struct shared *(*open)(uint32_t entries, int *err);
    void (*close)(struct shared *d);
    int (*notify)(struct shared *d);
    int (*room)(struct shared *d, const struct ratio_op *op);
    void (*queue)(struct shared *d, const struct ratio_op *op, struct held *held);
    int (*wait_min)(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);
    int (*reap)(int64_t handle, struct ratio_done *out, size_t cap);
} BACKENDS[] = {
    [URING] = {"uring", uring_open, uring_close, uring_notify, uring_room, uring_queue, uring_wait_min, uring_reap},
    [EPOLL] = {"epoll", ep_open, ep_close, ep_notify, ep_room, ep_queue, ep_wait_min, ep_reap},
};

// Written under `table_lock`, once; read by owners after their own open, and by any thread
// that calls wait or reap (owned() then refuses a handle that isn't its own).
static enum backend chosen;

#ifdef RATIO_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): forgets the choice, so the next open makes it
// again, in a child process whose parent chose already.
void ratio_test_unchoose(void) {
    __atomic_store_n(&chosen, UNCHOSEN, __ATOMIC_RELEASE);
}
#endif

static enum backend backend(void) {
    return __atomic_load_n(&chosen, __ATOMIC_ACQUIRE);
}

// Under `table_lock`, as every open: the backend RATIO_BACKEND names, if any; else io_uring,
// unless the OS refuses it (-ENOSYS: compiled out or too old; -EPERM: seccomp, as Docker's
// default profile, or kernel.io_uring_disabled), then epoll. Another error (-EMFILE,
// -ENOMEM, -EINVAL) settles nothing.
struct shared *backend_open(uint32_t entries, int *err) {
    enum backend b = backend();
    const char *forced = getenv("RATIO_BACKEND");
    for (enum backend k = URING; b == UNCHOSEN && forced && k <= EPOLL; k++) b = strcmp(forced, BACKENDS[k].name) ? b : k;
    struct shared *d = BACKENDS[b == UNCHOSEN ? URING : b].open(entries, err);
    switch (b) {
    case UNCHOSEN:
        if (d) b = URING;
        else if (*err == -RATIO_ENOSYS || *err == -RATIO_EPERM) d = BACKENDS[b = EPOLL].open(entries, err);
        break;
    case URING:
    case EPOLL:
        break;
    }
    __atomic_store_n(&chosen, b, __ATOMIC_RELEASE);
    return d;
}

void backend_close(struct shared *d) {
    BACKENDS[backend()].close(d);
}

int backend_notify(struct shared *d) {
    return BACKENDS[backend()].notify(d);
}

int backend_room(struct shared *d, const struct ratio_op *op) {
    return BACKENDS[backend()].room(d, op);
}

void backend_queue(struct shared *d, const struct ratio_op *op, struct held *held) {
    BACKENDS[backend()].queue(d, op, held);
}

int ratio_driver_wait(int64_t handle, uint32_t min_complete) {
    return ratio_driver_wait_min(handle, min_complete, 0, -1);
}

// No backend yet means no driver yet: any handle is stale or made up.
int ratio_driver_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    return backend() ? BACKENDS[backend()].wait_min(handle, min_complete, min_usec, max_ns) : -RATIO_EBADF;
}

int ratio_driver_reap(int64_t handle, struct ratio_done *out, size_t cap) {
    return backend() ? BACKENDS[backend()].reap(handle, out, cap) : -RATIO_EBADF;
}
