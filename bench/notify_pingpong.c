// Two threads, each with its own driver, wake each other N times with ratio_driver_notify: the
// cost of one cross-thread wake (a thread-per-core mailbox's, or work stealing's wake_one),
// as round trips per second and µs of CPU (user, system) per round trip. For docs/IO_URING.md:
// run it with RATIO_URING_OFF=msg_ring for the eventfd path.
//
//   make -C sys && cc -O2 -Isys -pthread -o notify_pingpong bench/notify_pingpong.c sys/build/libratio_driver.a
//   taskset -c 2,4 ./notify_pingpong 200000
#include "driver.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>

static int64_t drivers[2] = {-1, -1};
static long rounds;

// Waits until a notify ends a wait: a wait may end with nothing (CONTRACT.md §9), so it counts
// a wake only once the peer's turn says so.
static volatile long turn;

static void *side(void *arg) {
    long me = (long)arg;
    __atomic_store_n(&drivers[me], ratio_driver_open(8), __ATOMIC_RELEASE);
    struct ratio_done done[8];
    while (__atomic_load_n(&drivers[1 - me], __ATOMIC_ACQUIRE) < 0) {}
    for (long i = me; i < 2 * rounds; i += 2) {
        while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != i) {
            ratio_driver_wait(drivers[me], 1);
            ratio_driver_reap(drivers[me], done, 8);
        }
        __atomic_store_n(&turn, i + 1, __ATOMIC_RELEASE);
        ratio_driver_notify(drivers[1 - me]);
    }
    ratio_driver_close(drivers[me]);
    return NULL;
}

int main(int argc, char **argv) {
    rounds = argc > 1 ? atol(argv[1]) : 100000;
    pthread_t t[2];
    uint64_t start = ratio_clock_ns();
    for (long k = 0; k < 2; k++) pthread_create(&t[k], NULL, side, (void *)k);
    for (int k = 0; k < 2; k++) pthread_join(t[k], NULL);
    double s = (double)(ratio_clock_ns() - start) / 1e9;
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    double user = u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6, sys = u.ru_stime.tv_sec + u.ru_stime.tv_usec / 1e6;
    // rounds/s, user and system µs per round trip
    printf("%.0f %.3f %.3f\n", rounds / s, user * 1e6 / rounds, sys * 1e6 / rounds);
    return 0;
}
