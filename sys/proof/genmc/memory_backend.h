// A backend of plain memory under the real common.c, for the harnesses that check common.c's
// own atomics (returns.c, notify.c): no OS, no ops. Notify is an eventfd's write, a seq_cst
// add on the driver's counter, which a woken owner reads; that much is a model of the OS.
// Every hook a harness must not reach fails.

#include "harness.h"
#include "common.c"

struct ratio_driver {
    struct shared shared; // first, as in every backend
    uint64_t wakes;       // the eventfd's counter
};

const int ZC_COPIES = 0;

struct shared *backend_open(uint32_t entries, int *err) {
    (void)entries;
    (void)err;
    struct ratio_driver *d = malloc(sizeof *d);
    *d = (struct ratio_driver){.shared.fds = {10, 10}};
    return &d->shared;
}

void backend_close(struct shared *d) {
    free(d);
}

int backend_notify(struct shared *d) {
    __atomic_add_fetch(&((struct ratio_driver *)d)->wakes, 1, __ATOMIC_SEQ_CST);
    return 0;
}

// Ops and waits: no harness here pushes or waits.
int backend_room(struct shared *d, const struct ratio_op *op) UNREACHED
void backend_queue(struct shared *d, const struct ratio_op *op, struct held *held) UNREACHED
int ratio_driver_wait(int64_t h, uint32_t m) UNREACHED
int ratio_driver_reap(int64_t h, struct ratio_done *o, size_t c) UNREACHED
