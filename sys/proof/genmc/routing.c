// Target 2: IOCP's router epoch (iocp.c, `routing`; THROUGHPUT_NERFS.md #19). A MODEL, not
// the real code: iocp.c is Windows-only and its protocol is threaded through Win32 calls. Each
// atomic step below is iocp.c's, with the same ordering, and quotes its line: check.sh fails
// if any quoted line is no longer in iocp.c, so the model can't drift silently. The OS's
// ports are modelled as seq_cst stacks (a port is a kernel object: its post and dequeue are
// syscalls).
//
// The router routes two completions of driver d's ops, one batch each, and may fail either
// repost (a nondeterministic choice), putting the record on d's pending stack. Meanwhile the
// owner closes d and opens e on the same entry. Checked under RC11: nobody touches d after
// close frees it (GenMC: no use after free); each record is freed exactly once (GenMC: no
// double free; and the count) by whoever holds it last: close (posted, or pending) or the
// router (an orphan); and e never gets d's records.

#include <assert.h>
#include <genmc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

struct io {
    uint32_t index;
    uint64_t serial;
    struct io *pending; // on its driver's `pending`
    struct io *posted;  // in its driver's port
};

struct driver {
    uint64_t serial;
    struct io *pending; // the router pushes, the owner takes the whole stack
    struct io *port;    // the driver's port
};

static struct driver *ports[1];
static uint64_t routing;
static uint64_t freed;

// PostQueuedCompletionStatus, of a record or a wake (NULL).
static void post(struct driver *d, struct io *io) {
    if (!io) {
        __atomic_load_n(&d->port, __ATOMIC_SEQ_CST);
        return;
    }
    io->posted = __atomic_load_n(&d->port, __ATOMIC_SEQ_CST);
    while (!__atomic_compare_exchange_n(&d->port, &io->posted, io, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
}

static void free_orphan(struct io *io) {
    free(io);
    __atomic_add_fetch(&freed, 1, __ATOMIC_RELAXED);
}

static struct io *completions[2];

static void *route(void *arg) {
    (void)arg;
    for (int i = 0; i < 2; i++) {
        struct io *io = completions[i], *orphans = NULL;
        // iocp.c: __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        // iocp.c: struct ratio_driver *d = __atomic_load_n(&ports[io->index], __ATOMIC_SEQ_CST);
        struct driver *d = __atomic_load_n(&ports[io->index], __ATOMIC_SEQ_CST);
        // iocp.c: if (d && d->serial != io->serial) d = NULL;
        if (d && d->serial != io->serial) d = NULL;
        if (!d) {
            orphans = io;
        } else if (__VERIFIER_nondet_int()) {
            // iocp.c: io->pending = __atomic_load_n(&d->pending, __ATOMIC_RELAXED);
            io->pending = __atomic_load_n(&d->pending, __ATOMIC_RELAXED);
            // iocp.c: while (!__atomic_compare_exchange_n(&d->pending, &io->pending, io, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
            while (!__atomic_compare_exchange_n(&d->pending, &io->pending, io, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
            post(d, NULL);
        } else {
            post(d, io);
        }
        // iocp.c: __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        if (orphans) free_orphan(orphans);
    }
    return NULL;
}

// backend_close, from its NULL store on (its CancelIoEx calls only make completions come).
static void close_driver(struct driver *d) {
    // iocp.c: __atomic_store_n(&ports[d->index], NULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&ports[0], NULL, __ATOMIC_SEQ_CST);
    // iocp.c: uint64_t batch = __atomic_load_n(&routing, __ATOMIC_SEQ_CST);
    uint64_t batch = __atomic_load_n(&routing, __ATOMIC_SEQ_CST);
    // iocp.c: while (batch % 2 && __atomic_load_n(&routing, __ATOMIC_SEQ_CST) == batch) SwitchToThread();
    while (batch % 2 && __atomic_load_n(&routing, __ATOMIC_SEQ_CST) == batch) {}
    for (struct io *io = __atomic_exchange_n(&d->port, NULL, __ATOMIC_SEQ_CST), *next; io; io = next) {
        next = io->posted;
        free_orphan(io);
    }
    // iocp.c: for (struct io *io = __atomic_exchange_n(&d->pending, NULL, __ATOMIC_ACQUIRE), *next; io; io = next) {
    for (struct io *io = __atomic_exchange_n(&d->pending, NULL, __ATOMIC_ACQUIRE), *next; io; io = next) {
        next = io->pending;
        free_orphan(io);
    }
    free(d);
}

// backend_open's driver, published.
static struct driver *open_driver(uint64_t serial) {
    struct driver *d = malloc(sizeof *d);
    *d = (struct driver){.serial = serial};
    // iocp.c: __atomic_store_n(&ports[index], d, __ATOMIC_RELEASE);
    __atomic_store_n(&ports[0], d, __ATOMIC_RELEASE);
    return d;
}

int main(void) {
    struct driver *d = open_driver(1);
    for (int i = 0; i < 2; i++) {
        completions[i] = malloc(sizeof *completions[i]);
        *completions[i] = (struct io){.index = 0, .serial = 1};
    }
    pthread_t router;
    pthread_create(&router, NULL, route, NULL);
    close_driver(d);
    struct driver *e = open_driver(2);
    pthread_join(router, NULL);
    assert(!e->port && !e->pending);
    assert(freed == 2);
    free(e);
    return 0;
}
