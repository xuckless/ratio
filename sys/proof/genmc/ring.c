// Target 3: io_uring's ring indices (uring.c: free_sqes, next_sqe, submit, reap), the real
// uring.c and common.c over a kernel thread that plays the other side of the rings: it takes
// each SQE once the tail store that published it is visible (acquire), lets go of its slot
// with a release store of sq_head, and posts each completion into a CQE slot only once the
// driver's release store of cq_head freed it, then publishes it with a release store of
// cq_tail. Two SQEs and one CQE (the kernel's CQ is never smaller than its SQ; the protocol
// is the same), so both rings wrap while ops are in flight.
//
// The kernel runs beside the owner here, as with SQPOLL, not only inside io_uring_enter: the
// weakest the driver may assume. Checked under RC11: no SQE or CQE byte races, so the driver
// never fills an SQE the kernel may still read and never reads a CQE before its tail; the
// kernel reads each op as pushed, once, in order; and the owner reaps each completion once,
// with the kernel's result.

#define ENTRIES 2
#define CQES 1
// Its kernel thread serves every SQE, so an enter never waits for one here.
#define ENTERED(min) (void)(min)
#include "fake_ring.h"

#define OPS 3

static void *kernel(void *arg) {
    (void)arg;
    uint32_t head = 0, tail = 0;
    int seen[OPS + 1] = {0};
    // Each op once, and the notify read the first wait arms, which it holds.
    for (int k = 0; k < OPS + 1; k++) {
        while (__atomic_load_n(&ring.sq_tail, __ATOMIC_ACQUIRE) == head) {}
        struct io_uring_sqe *sqe = &sqes[ring.sq_array[head & (ENTRIES - 1)]];
        uint64_t user = sqe->user_data;
        uint8_t opcode = sqe->opcode;
        __atomic_store_n(&ring.sq_head, ++head, __ATOMIC_RELEASE);
        if (user == NOTIFY_USER) {
            assert(opcode == IORING_OP_READ && !seen[0]++);
            continue;
        }
        assert(opcode == IORING_OP_NOP && user >= 1 && user <= OPS && !seen[user]++);
        while (tail - __atomic_load_n(&ring.cq_head, __ATOMIC_ACQUIRE) == CQES) {}
        ring.cqes[tail & (CQES - 1)] = (struct io_uring_cqe){.user_data = user, .res = (int32_t)user * 10};
        __atomic_store_n(&ring.cq_tail, ++tail, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int64_t h;
static int taken[OPS + 1];

// Reaps until `want` completions in all, trying at most OPS times; an execution where the kernel
// is slower than that is dropped (GenMC's assume), not failed.
static void reap_to(int want) {
    int got = 0;
    for (int k = 1; k <= OPS; k++) got += taken[k];
    for (int tries = 0; tries < OPS && got < want; tries++) {
        struct ratio_done done[OPS];
        int n = ratio_driver_reap(h, done, OPS);
        assert(n >= 0);
        for (int i = 0; i < n; i++) {
            assert(done[i].user >= 1 && done[i].user <= OPS && !taken[done[i].user]++);
            assert(done[i].result == (int32_t)done[i].user * 10);
        }
        got += n;
    }
    __VERIFIER_assume(got == want);
}

static void push_nop(uint64_t user) {
    struct ratio_op nop = {.opcode = RATIO_NOP, .fd = -1, .user = user};
    __VERIFIER_assume(ratio_driver_push(h, &nop, NULL, 0) == 0);
}

int main(void) {
    h = ratio_driver_open(ENTRIES);
    assert(h >= 0);
    pthread_t thread;
    pthread_create(&thread, NULL, kernel, NULL);
    push_nop(1);
    push_nop(2);
    assert(ratio_driver_wait(h, 0) >= 0);
    reap_to(2);
    // The third reuses the first's SQE, and its CQE goes where the first's was.
    push_nop(3);
    assert(ratio_driver_wait(h, 0) >= 0);
    reap_to(3);
    pthread_join(thread, NULL);
    assert(ratio_driver_close(h) == 0);
    return 0;
}
