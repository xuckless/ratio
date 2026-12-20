// kqueue backend of the ratio driver ABI (driver.h), for macOS and FreeBSD. common.c keeps
// the handles, held data and push's checks; this file emulates completions on a readiness
// API (CONTRACT.md §14, "kqueue"):
//
// - wait starts each queued op in push order by trying its syscall at once, into or from
//   the driver's own buffer. One that would block joins its fd's list for EVFILT_READ or
//   EVFILT_WRITE, and is tried again each time that filter fires. Several ops share one
//   fd's filter, which is armed one-shot whenever its list is not empty.
// - TIMEOUT is an EVFILT_TIMER, notify an EVFILT_USER: the kqueue is the driver's only fd.
// - A completed op queues its completion here, which reap hands out.

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

// What an op waits for when its first try would block: its fd's filter, or a timer. Ops
// without a row never wait.
// SEND_ZC is SEND here: every one is sent from a copy (common.h).
const int ZC_COPIES = 1;

static const short FILTER[RATIO_OPCODES] = {
    [RATIO_READ] = EVFILT_READ,
    [RATIO_WRITE] = EVFILT_WRITE,
    [RATIO_CONNECT] = EVFILT_WRITE,
    [RATIO_RECV] = EVFILT_READ,
    [RATIO_SEND] = EVFILT_WRITE,
    [RATIO_TIMEOUT] = EVFILT_TIMER,
    [RATIO_READABLE] = EVFILT_READ,
    [RATIO_SENDTO] = EVFILT_WRITE,
    [RATIO_RECVFROM] = EVFILT_READ,
    [RATIO_SEND_ZC] = EVFILT_WRITE,
    [RATIO_RECV_DGRAM] = EVFILT_READ,
    [RATIO_SENDMSG] = EVFILT_WRITE,
    [RATIO_RECVMSG] = EVFILT_READ,
};

// SEND never raises SIGPIPE: FreeBSD has MSG_NOSIGNAL; macOS sets SO_NOSIGPIPE first.
#if defined(MSG_NOSIGNAL) && !defined(__APPLE__)
#define SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define SEND_FLAGS MSG_DONTWAIT
#endif

// The most entries open takes, as io_uring's.
#define MAX_ENTRIES 32768
// kevent changes batched per call, and events taken per call.
#define CHANGES 64
// Ops wait only on fds below this, as the driver's own fds are (common.c); one above
// completes with -EBADF.
#define WATCH_FDS (1u << 20)
// No op: ends a list.
#define NONE UINT32_MAX
// attempt's result for an op that would block.
#define WAIT INT32_MIN

// One op's lifecycle: pushed, started and waiting on its fd's filter or on a timer, and
// FREE again once it completed.
enum phase { FREE, QUEUED, WATCHING, TIMING };

struct op {
    uint64_t user;
    uint64_t arg;   // READ, WRITE: the file position; CANCEL: the target's user; OPENAT: the mode;
                    // FTRUNCATE: the length
    uint64_t flags; // OPENAT: RATIO_O_*; FSYNC: RATIO_FSYNC_DATA (op->len)
    uint8_t *bytes; // the op's held data, or NULL
    size_t len;
    int32_t fd;
    uint32_t opcode;
    uint32_t next;  // the next op in its fd's list, or in the free list
    uintptr_t seq;  // moves on at each use of the record, so a timer's event names one use
    uint32_t msg_flags; // RECVFROM, RECV_DGRAM, RECVMSG: RATIO_MSG_TRUNC, for reaped
    enum phase phase;
};

// The ops waiting on one fd's filter, oldest first, and whether the filter is armed.
struct watch {
    uint32_t head, tail;
    int armed;
};

struct ratio_driver {
    struct shared shared; // fds: the kqueue, twice
    uint32_t entries;
    // Pushed ops not yet started, in push order.
    uint32_t *queue;
    uint32_t queued;
    // Op records, and the free ones' list. `live`: those not FREE.
    struct op *ops;
    uint32_t ops_cap, free, live;
    // By fd: [0] the ops waiting for EVFILT_READ, [1] for EVFILT_WRITE.
    struct watch (*watches)[2];
    uint32_t watches_cap;
    // Completions ready to reap, from done[done_head]; flags bit 0 marks an op with data's own,
    // the bits above its RATIO_MSG_* flags.
    // There is always room for one per live op, so finishing never fails.
    struct ratio_done *done;
    size_t done_head, done_len, done_cap;
    struct kevent changes[CHANGES];
    int nchanges;
    struct kevent events[CHANGES];
    struct kevent receipts[CHANGES];
    // A notify arrived and hasn't yet ended a wait.
    int woken;
};

static const struct timespec ZERO;

static int32_t cancel(struct ratio_driver *d, uint64_t user);

static struct ratio_driver *driver(struct shared *s) {
    return (struct ratio_driver *)s;
}

static int kq(const struct ratio_driver *d) {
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

static void dispatch(struct ratio_driver *d, const struct kevent *ev);

// Hands the kernel the pending changes without waiting. Each asks for a receipt, so the
// call takes none of the kqueue's events; a change that failed fails its ops.
static void flush(struct ratio_driver *d) {
    for (int k = 0; k < d->nchanges; k++) d->changes[k].flags |= EV_RECEIPT;
    int n = kevent(kq(d), d->changes, d->nchanges, d->receipts, d->nchanges, &ZERO);
    for (int k = 0; n < 0 && k < d->nchanges; k++) {
        d->receipts[k] = d->changes[k];
        d->receipts[k].flags |= EV_ERROR;
        d->receipts[k].data = errno;
    }
    n = n < 0 ? d->nchanges : n;
    d->nchanges = 0;
    for (int k = 0; k < n; k++) dispatch(d, &d->receipts[k]);
}

// Adds a change for the next kevent call.
static void change(struct ratio_driver *d, uintptr_t ident, short filter, unsigned short flags, unsigned fflags,
                   intptr_t data, uintptr_t udata) {
    if (d->nchanges == CHANGES) flush(d);
    EV_SET(&d->changes[d->nchanges], ident, filter, flags, fflags, data, (void *)udata);
    d->nchanges++;
}

// Arms the filter of fd's list `side` if it has ops and isn't armed.
static void arm(struct ratio_driver *d, uint32_t fd, int side) {
    struct watch *w = &d->watches[fd][side];
    if (w->armed || w->head == NONE) return;
    change(d, fd, side ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, 0);
    w->armed = 1;
}

// Makes op i, whose try would block, wait on its fd's filter.
static void watch(struct ratio_driver *d, uint32_t i) {
    struct op *o = &d->ops[i];
    if (o->fd < 0 || (uint32_t)o->fd >= WATCH_FDS) {
        finish(d, i, -RATIO_EBADF);
        return;
    }
    if ((uint32_t)o->fd >= d->watches_cap) {
        uint32_t cap = d->watches_cap ? d->watches_cap : 64;
        while (cap <= (uint32_t)o->fd) cap *= 2;
        struct watch(*grown)[2] = realloc(d->watches, cap * sizeof *grown);
        if (!grown) {
            finish(d, i, -RATIO_ENOMEM);
            return;
        }
        for (uint32_t fd = d->watches_cap; fd < cap; fd++) {
            grown[fd][0] = grown[fd][1] = (struct watch){NONE, NONE, 0};
        }
        d->watches = grown;
        d->watches_cap = cap;
    }
    int side = FILTER[o->opcode] == EVFILT_WRITE;
    struct watch *w = &d->watches[o->fd][side];
    o->phase = WATCHING;
    o->next = NONE;
    // An empty list registers again: its filter may be armed in name only, left by a cancel
    // that emptied it, after which the fd was closed (and the knote with it) and the number
    // reused. EV_ADD on a live knote just re-arms it.
    if (w->tail == NONE) {
        w->head = i;
        w->armed = 0;
    } else {
        d->ops[w->tail].next = i;
    }
    w->tail = i;
    arm(d, (uint32_t)o->fd, side);
}

// Sets O_NONBLOCK on fd, which pipes and files need, having no per-call flag. It changes
// the open file for every holder (CONTRACT.md §14). 0, or -1 with errno.
static int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : flags & O_NONBLOCK ? 0 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// A syscall's count, WAIT if it failed with `waits`, or its error.
static int32_t result(ssize_t n, int waits) {
    return n >= 0 ? (int32_t)n : errno == waits ? WAIT : error_of(errno);
}

// Tries op i: its first try at start (ev NULL), or again once its filter or timer fired.
// Gives its result, or WAIT. One arm per opcode.
static int32_t attempt(struct ratio_driver *d, uint32_t i, const struct kevent *ev) {
    struct op *o = &d->ops[i];
    switch (o->opcode) {
    case RATIO_NOP:
        return 0;
    case RATIO_READ: {
        if (!ev && nonblocking(o->fd) < 0) return error_of(errno);
        ssize_t n = o->arg == UINT64_MAX ? read(o->fd, o->bytes, o->len) : pread(o->fd, o->bytes, o->len, (off_t)o->arg);
        // A pipe or socket has no position: io_uring ignores it there, and so does this.
        if (n < 0 && errno == ESPIPE) n = read(o->fd, o->bytes, o->len);
        return result(n, EAGAIN);
    }
    case RATIO_WRITE: {
        if (!ev && nonblocking(o->fd) < 0) return error_of(errno);
        ssize_t n = o->arg == UINT64_MAX ? write(o->fd, o->bytes, o->len) : pwrite(o->fd, o->bytes, o->len, (off_t)o->arg);
        if (n < 0 && errno == ESPIPE) n = write(o->fd, o->bytes, o->len);
        return result(n, EAGAIN);
    }
    case RATIO_ACCEPT: {
        // ACCEPT never waits: a blocking listener is made non-blocking.
        if (nonblocking(o->fd) < 0) return error_of(errno);
        int fd = accept(o->fd, NULL, NULL);
        if (fd < 0) return error_of(errno);
        // The new fd is blocking and close-on-exec; a BSD accept gives it the listener's O_NONBLOCK.
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
            int err = error_of(errno);
            close(fd);
            return err;
        }
        return fd;
    }
    case RATIO_CONNECT: {
        if (ev) {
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
        return r == 0 ? 0 : err == EINPROGRESS ? WAIT : error_of(err);
    }
    case RATIO_RECV:
        return result(recv(o->fd, o->bytes, o->len, MSG_DONTWAIT), EAGAIN);
    // SEND_ZC is SEND: a readiness API has no zero-copy send to wait on.
    case RATIO_SEND:
    case RATIO_SEND_ZC:
    case RATIO_SENDTO:
    case RATIO_SENDMSG: {
#ifdef SO_NOSIGPIPE
        int on = 1;
        if (!ev) setsockopt(o->fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
        if (o->opcode != RATIO_SENDTO && o->opcode != RATIO_SENDMSG) return result(send(o->fd, o->bytes, o->len, SEND_FLAGS), EAGAIN);
        // A SENDMSG names no destination for the connected peer, and its control messages.
        struct head *h = (struct head *)o->bytes;
        struct mhead *mh = o->opcode == RATIO_SENDMSG ? (struct mhead *)o->bytes : NULL;
        struct iovec iov = {o->bytes + OPCODES[o->opcode].head, o->len};
        struct msghdr m = {.msg_name = h->addr_len ? h->addr : NULL, .msg_namelen = (socklen_t)h->addr_len, .msg_iov = &iov, .msg_iovlen = 1,
                           .msg_control = mh && mh->control_len ? mh->control : NULL, .msg_controllen = mh ? mh->control_len : 0};
        return result(sendmsg(o->fd, &m, SEND_FLAGS), EAGAIN);
    }
    // One datagram: a RECVFROM's sender, a RECVMSG's control messages and either's truncation go
    // to the op at once, since the call is done here. A RECV_DGRAM asks for no sender.
    case RATIO_RECVFROM:
    case RATIO_RECV_DGRAM:
    case RATIO_RECVMSG: {
        uint32_t head = OPCODES[o->opcode].head;
        struct head *h = head ? (struct head *)o->bytes : NULL;
        struct mhead *mh = head == sizeof *mh ? (struct mhead *)o->bytes : NULL;
        struct iovec iov = {o->bytes + head, o->len};
        struct msghdr m = {.msg_name = h ? h->addr : NULL, .msg_namelen = h ? sizeof h->addr : 0, .msg_iov = &iov, .msg_iovlen = 1,
                           .msg_control = mh ? mh->control : NULL, .msg_controllen = mh ? CONTROL : 0};
        ssize_t n = recvmsg(o->fd, &m, MSG_DONTWAIT);
        if (h) h->addr_len = n < 0 ? 0 : (int32_t)m.msg_namelen;
        if (mh && n >= 0) mh->control_len = (uint32_t)m.msg_controllen;
        o->msg_flags = n >= 0 && (m.msg_flags & MSG_TRUNC) ? RATIO_MSG_TRUNC : 0;
        return result(n, EAGAIN);
    }
    case RATIO_CLOSE: {
        // Only EBADF leaves no fd closed: after EINTR or EIO the number is gone too.
        int err = close(o->fd) < 0 ? errno : 0;
        if (err == EBADF) return -RATIO_EBADF;
        // kqueue dropped the fd's filters with it: its ops would wait forever, or run on
        // whatever file reuses the number. They are cut off, as io_uring cancels (CONTRACT.md §10).
        for (int side = 0; side < 2 && (uint32_t)o->fd < d->watches_cap; side++) {
            struct watch *w = &d->watches[o->fd][side];
            for (uint32_t k = w->head; k != NONE; k = w->head) {
                drop(d, w, k);
                finish(d, k, -RATIO_ECANCELED);
            }
            w->armed = 0;
        }
        return err ? error_of(err) : 0;
    }
    case RATIO_TIMEOUT: {
        if (ev) return -RATIO_ETIME;
        int64_t t[2];
        memcpy(t, o->bytes, sizeof t);
        if (t[0] < 0 || t[1] < 0) return -RATIO_EINVAL;
        int64_t ns = t[0] > (INT64_MAX - t[1]) / 1000000000 ? INT64_MAX : t[0] * 1000000000 + t[1];
        change(d, i, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS, (intptr_t)ns, o->seq);
        return WAIT;
    }
    case RATIO_CANCEL:
        return cancel(d, o->arg);
    // A file is always ready, and kqueue has no file ops: the blocking call, here (THROUGHPUT_NERFS.md).
    case RATIO_OPENAT:
    case RATIO_FSYNC:
    case RATIO_STATX:
    case RATIO_FTRUNCATE:
        return file_op(o->opcode, o->fd, o->bytes, o->flags, o->arg);
    case RATIO_READABLE:
        return ev ? POLLIN | (ev->flags & EV_EOF ? POLLHUP : 0) : WAIT;
    }
    return -RATIO_EINVAL;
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
    if (o->phase == TIMING) change(d, found, EVFILT_TIMER, EV_DELETE, 0, 0, o->seq);
    else drop(d, &d->watches[o->fd][FILTER[o->opcode] == EVFILT_WRITE], found);
    finish(d, found, -RATIO_ECANCELED);
    return 0;
}

// One event from kevent: a wake, a timer, or a filter whose ops are tried again. An
// EV_ERROR event, a change that failed, fails the ops behind it; a receipt does nothing.
static void dispatch(struct ratio_driver *d, const struct kevent *ev) {
    int failed = (ev->flags & EV_ERROR) != 0;
    if (failed && ev->data == 0) return;
    switch (ev->filter) {
    case EVFILT_USER:
        d->woken = 1;
        return;
    case EVFILT_TIMER: {
        // A deleted timer's receipt or late event names a record since reused, or freed.
        uintptr_t i = ev->ident;
        if (i < d->ops_cap && d->ops[i].phase == TIMING && d->ops[i].seq == (uintptr_t)ev->udata) {
            finish(d, (uint32_t)i, failed ? error_of((int)ev->data) : attempt(d, (uint32_t)i, ev));
        }
        return;
    }
    case EVFILT_READ:
    case EVFILT_WRITE: {
        if (ev->ident >= d->watches_cap) return;
        int side = ev->filter == EVFILT_WRITE;
        struct watch *w = &d->watches[ev->ident][side];
        w->armed = 0;
        for (uint32_t i = w->head, next; i != NONE; i = next) {
            next = d->ops[i].next;
            int32_t r = failed ? error_of((int)ev->data) : attempt(d, i, ev);
            if (r == WAIT) continue;
            drop(d, w, i);
            finish(d, i, r);
        }
        arm(d, (uint32_t)ev->ident, side);
        return;
    }
    }
}

void backend_close(struct shared *s) {
    struct ratio_driver *d = driver(s);
    if (kq(d) >= 0) close(kq(d));
    free(d->queue);
    free(d->ops);
    free(d->watches);
    free(d->done);
    free(d);
}

struct shared *backend_open(uint32_t entries, int *err) {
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
    d->shared.fds[0] = d->shared.fds[1] = kqueue();
    struct kevent wake;
    EV_SET(&wake, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kq(d) < 0 || fcntl(kq(d), F_SETFD, FD_CLOEXEC) < 0 || kevent(kq(d), &wake, 1, NULL, 0, NULL) < 0) {
        *err = error_of(errno);
        backend_close(&d->shared);
        return NULL;
    }
    return &d->shared;
}

int backend_notify(struct shared *s) {
    struct kevent wake;
    EV_SET(&wake, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    return kevent(s->fds[0], &wake, 1, NULL, 0, NULL) < 0 ? error_of(errno) : 0;
}

int backend_room(struct shared *s, const struct ratio_op *op) {
    (void)op;
    struct ratio_driver *d = driver(s);
    if (d->queued == d->entries) return -RATIO_EBUSY;
    if (d->free == NONE) {
        uint32_t cap = d->ops_cap ? d->ops_cap * 2 : 64;
        struct op *grown = realloc(d->ops, cap * sizeof *grown);
        if (!grown) return -RATIO_ENOMEM;
        for (uint32_t i = d->ops_cap; i < cap; i++) grown[i] = (struct op){.next = i + 1 < cap ? i + 1 : NONE};
        d->ops = grown;
        d->free = d->ops_cap;
        d->ops_cap = cap;
    }
    if (d->done_len + d->live + 1 > d->done_cap) {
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

void backend_queue(struct shared *s, const struct ratio_op *op, struct held *held) {
    struct ratio_driver *d = driver(s);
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
        .seq = o->seq + 1,
        .phase = QUEUED,
    };
    if (held) held->op = i;
    d->queue[d->queued++] = i;
    d->live++;
}

int ratio_driver_wait(int64_t handle, uint32_t min_complete) {
    return ratio_driver_wait_min(handle, min_complete, 0, -1);
}

int ratio_driver_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t started = d->queued;
    for (uint32_t k = 0; k < started; k++) {
        uint32_t i = d->queue[k];
        int32_t r = attempt(d, i, NULL);
        if (r != WAIT) finish(d, i, r);
        else if (FILTER[d->ops[i].opcode] == EVFILT_TIMER) d->ops[i].phase = TIMING;
        else watch(d, i);
    }
    d->queued = 0;
    // Block only while fewer than min_complete completions, a wake counting as one, are ready;
    // with one ready, only until min_usec from the start; with none, only until max_ns.
    uint64_t start = ratio_clock_ns(), gather = start + (uint64_t)min_usec * 1000;
    uint64_t end = max_ns >= 0 && (uint64_t)max_ns < UINT64_MAX - start ? start + (uint64_t)max_ns : UINT64_MAX;
    for (int block = 1; block;) {
        size_t ready = d->done_len - d->done_head + (size_t)d->woken;
        uint64_t until = min_usec && ready && gather < end ? gather : end, now = ratio_clock_ns();
        block = block && min_complete > ready && now < until;
        uint64_t left = now < until ? until - now : 0;
        struct timespec span = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
        int n = kevent(kq(d), d->changes, d->nchanges, d->events, CHANGES, !block ? &ZERO : until == UINT64_MAX ? NULL : &span);
        if (n < 0) {
            // A signal comes after the changes went in; other errors keep them for the next wait.
            if (errno == EINTR) d->nchanges = 0;
            return error_of(errno);
        }
        d->nchanges = 0;
        for (int k = 0; k < n; k++) dispatch(d, &d->events[k]);
        block = block && min_complete > d->done_len - d->done_head + (size_t)d->woken;
    }
    // The wake ended this wait, or came with what did.
    if (min_complete) d->woken = 0;
    return (int)started;
}

int ratio_driver_reap(int64_t handle, struct ratio_done *out, size_t cap) {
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
