// Z3 4.16.0 via Why3 1.8.2 (z3_487 driver) proves `assert \false` in y1 and y4, which are reachable.
// Alt-Ergo 2.4.3 and CVC5 1.3.4 prove none of them, as they should not. ISSUES.md, "Proof tool issues", 1.
// Run: frama-c -wp -wp-prover z3 z3_unsound_repro.c   (then: -wp-prover alt-ergo,cvc5)
#include <stdint.h>
void y1(uint64_t id) { if ((uint32_t)id != 5) return; /*@ assert \false; */ }
void y2(uint64_t id) { if ((id >> 20) != 5) return; /*@ assert \false; */ }
void y3(uint64_t id) { if ((id | 4) != 5) return; /*@ assert \false; */ }
void y4(uint64_t id) { if ((id & 1023) != 5) return; /*@ assert \false; */ }
void y5(uint32_t id) { if ((id & 1023u) != 5) return; /*@ assert \false; */ }
void y6(uint64_t id) { if ((id << 3) != 40) return; /*@ assert \false; */ }
