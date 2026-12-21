// Target 5: notify by MSG_RING (uring.c: backend_notify's wake states, reap's NOTIFY_USER row and
// wait's rewake), the real uring.c and common.c over fake_ring.h, whose SEND_MSG_RING posts a CQE
// from the notifier's thread. One thread notifies three times; the owner, meanwhile, reaps once.
//
// Checked under RC11: no wake is lost. After the notifies returned, the owner's next wait that
// may block finds a CQE to end it, or is made not to block (a notify skipped while one was
// posted, owed by the reap that took the posted one); and notifies coalesce: never more than
// two wake CQEs unreaped (one the reap took but hasn't freed yet, and one more), CQES = 2.

#define ENTRIES 2
#define CQES 2
static int ending;
// The last wait must not block on an empty CQ.
#define ENTERED(min) assert(!ending || (min) == 0 || __atomic_load_n(&ring.cq_tail, __ATOMIC_ACQUIRE) != __atomic_load_n(&ring.cq_head, __ATOMIC_RELAXED))
#include "fake_ring.h"

static int64_t h;

static void *notifier(void *arg) {
    (void)arg;
    for (int k = 0; k < 3; k++) assert(ratio_driver_notify(h) == 0);
    return NULL;
}

int main(void) {
    h = ratio_driver_open(ENTRIES);
    assert(h >= 0);
    pthread_t thread;
    pthread_create(&thread, NULL, notifier, NULL);
    struct ratio_done done[CQES];
    assert(ratio_driver_reap(h, done, CQES) == 0);
    pthread_join(thread, NULL);
    ending = 1;
    assert(ratio_driver_wait(h, 1) >= 0);
    assert(ratio_driver_close(h) == 0);
    return 0;
}
