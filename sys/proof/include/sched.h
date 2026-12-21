// Frama-C/WP and Eva only: Frama-C's sched.h, and glibc's CPU affinity it lacks
// (bits/cpu-set.h and sched.h of glibc 2.43), for ratio_pin_thread.
#ifndef RATIO_PROOF_SCHED_H
#define RATIO_PROOF_SCHED_H
#include_next <sched.h>
#include <string.h>

#define CPU_SETSIZE 1024
typedef struct {
    unsigned long __bits[CPU_SETSIZE / (8 * sizeof(unsigned long))];
} cpu_set_t;
#define CPU_ZERO(s) memset(s, 0, sizeof(cpu_set_t))
#define CPU_SET(c, s) ((size_t)(c) / 8 < sizeof(cpu_set_t) ? ((s)->__bits[(size_t)(c) / 64] |= 1UL << ((size_t)(c) % 64)) : 0)
#define CPU_ISSET(c, s) ((size_t)(c) / 8 < sizeof(cpu_set_t) ? ((s)->__bits[(size_t)(c) / 64] & (1UL << ((size_t)(c) % 64))) != 0 : 0)

/*@ requires size == sizeof(cpu_set_t) && \valid(mask);
    assigns \result, *mask \from pid;
*/
int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *mask);
/*@ requires size == sizeof(cpu_set_t) && \valid_read(mask);
    assigns \result \from pid, *mask;
*/
int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *mask);
#endif
