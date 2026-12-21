// Frama-C/WP only: common.h includes it under __FRAMAC__, so no build sees it. It holds
// what the proofs take as given about the compiler, libc and threads, each as narrow as
// the code needs and each with why it holds (docs/DRIVER_PROOFS.md, "Assumptions").

#ifndef RATIO_PROOF_H
#define RATIO_PROOF_H

#include <stdlib.h>
#include <string.h>

// Threads are out of WP's scope: an atomic is a plain access by the one thread WP reasons
// about. What the atomics are for (owner handoff, cross-thread notify) is TSan's and
// driver_test's thread tests' to check.
#define __atomic_load_n(p, order) (*(p))
#define __atomic_store_n(p, v, order) ((void)(*(p) = (v)))
#define __atomic_add_fetch(p, v, order) (*(p) += (v))
#define __atomic_exchange_n(p, v, order) ({ __typeof__(*(p)) old_ = *(p); *(p) = (v); old_; })

// GCC and Clang: the leading zero bits of a nonzero 64-bit value, so x lies in
// [2^(63 - r), 2^(64 - r)).
/*@ requires x != 0;
    assigns \nothing;
    ensures 0 <= \result <= 63;
    ensures (1 << (63 - \result)) <= x < (1 << (64 - \result));
    // Two cases of the same fact, which provers can't derive (they need the powers of 2 to
    // grow), at class_of's bounds: x below 2^26, RATIO_MAX_DATA, has at least 38 leading
    // zeros, and x of at least 2^6 at most 57.
    ensures x < 0x4000000 ==> \result >= 38;
    ensures x >= 64 ==> \result <= 57;
*/
int __builtin_clzll(unsigned long long x);


#endif
