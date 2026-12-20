// CPU noise for bench/tpc.py: one busy-looping thread pinned to each CPU in CPULIST.
//
//   spin CPULIST SECONDS        e.g. spin 0,2-3 10
//   cc -O2 -pthread -o spin spin.c
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void *busy(void *arg) {
    (void)arg;
    for (;;) {}
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: spin CPULIST SECONDS\n");
        return 2;
    }
    // CPULIST is comma-separated CPUs or ranges A-B.
    for (char *p = argv[1]; *p;) {
        char *end;
        long lo = strtol(p, &end, 10), hi = *end == '-' ? strtol(end + 1, &end, 10) : lo;
        if (end == p || (*end && *end != ',') || lo < 0 || hi < lo || hi >= CPU_SETSIZE) {
            fprintf(stderr, "spin: bad CPULIST %s\n", argv[1]);
            return 2;
        }
        for (long c = lo; c <= hi; c++) {
            pthread_attr_t a;
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(c, &set);
            pthread_attr_init(&a);
            pthread_attr_setaffinity_np(&a, sizeof set, &set);
            pthread_t t;
            if (pthread_create(&t, &a, busy, NULL)) {
                perror("pthread_create");
                return 1;
            }
        }
        p = *end ? end + 1 : end;
    }
    sleep(atoi(argv[2]));
    return 0;
}
