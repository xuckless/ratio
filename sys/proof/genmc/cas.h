// Forced into every harness (check.sh: -include cas.h). The driver's CAS loops use weak CASes,
// and GenMC explores a weak CAS's spurious failures, so a loop around one never runs out of
// executions. Strong is sound for them: each loop retries with the value its CAS read, so a
// spurious failure is only a slower thread, an interleaving GenMC explores anyway.
#define __atomic_compare_exchange_n(p, expected, desired, weak, success, failure) \
    __atomic_compare_exchange_n(p, expected, desired, 0, success, failure)
