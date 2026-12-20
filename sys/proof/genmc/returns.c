// Target 1: the lease return stack (driver 2.4, common.c: ratio_buf_return, take_returns).
// Two threads give lent buffers back while the owner empties the stack (owned()) and closes.
// One buffer is given back twice, a double give-back racing its first. Three give-backs:
// a fourth makes the run take most of an hour.
//
// Checked, in every execution under RC11: each give-back gives 0 or -EBADF; a buffer is freed
// exactly when one of its give-backs gave 0, never twice (the pool's free check); one whose
// give-backs all gave -EBADF stays allocated, as a LENT buffer at close; every stack node is
// freed (no lost id); the owner counts as dropped exactly the extra give-backs; and no
// access races. The pool hands a freed node's address straight to the next give-back, so
// an ABA on the stack's head would show.

#include "memory_backend.h"

#define BUFFERS 2
static uint64_t ids[BUFFERS];
static uint8_t *bytes[BUFFERS];
// What each thread gives back, in order (-1: nothing), and what it got.
static const int GIVES[2][2] = {{0, -1}, {1, 0}};
static int got[2][2];

static void *give(void *arg) {
    int t = (int)(intptr_t)arg;
    for (int k = 0; k < 2 && GIVES[t][k] >= 0; k++) got[t][k] = ratio_buf_return(ids[GIVES[t][k]]);
    return NULL;
}

int main(void) {
    int64_t h = ratio_driver_open(4);
    assert(h >= 0);
    for (int i = 0; i < BUFFERS; i++) assert(ratio_buf_alloc(h, 1, &ids[i], &bytes[i]) == 0);
    pthread_t threads[2];
    for (intptr_t t = 0; t < 2; t++) pthread_create(&threads[t], NULL, give, (void *)t);
    // The owner meanwhile: one call, which empties the stack, then close.
    assert(ratio_buf_free(h, 0) == -RATIO_ENOENT);
    assert(ratio_driver_close(h) == 0);
    for (int t = 0; t < 2; t++) pthread_join(threads[t], NULL);

    int accepted = 0, freed = 0, given[BUFFERS] = {0};
    for (int t = 0; t < 2; t++) {
        for (int k = 0; k < 2 && GIVES[t][k] >= 0; k++) {
            assert(got[t][k] == 0 || got[t][k] == -RATIO_EBADF);
            accepted += got[t][k] == 0;
            given[GIVES[t][k]] |= got[t][k] == 0;
        }
    }
    for (int i = 0; i < BUFFERS; i++) {
        freed += given[i];
        assert(((struct block *)bytes[i])->live == !given[i]);
    }
    // Live now: the buffers never freed, and nothing else (every node was freed).
    int live = 0;
    for (int i = 0; i < BLOCKS; i++) live += blocks[i].live;
    assert(live == BUFFERS - freed);
    assert(ratio_test_dropped_returns == (uint64_t)(accepted - freed));
    return 0;
}
