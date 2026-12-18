# Rattle issues met while building ratio

Each entry has what happened, a repro or a pointer, and whether it was filed upstream.

## Limits documented upstream (shaped the design, not filed)

1. **No io_uring, mmap or raw syscall in the library.** `docs/GUIDE.md`, "What is missing": `os::linux` has only some system calls. ratio puts its syscalls in a C driver (`sys/`) behind FFI.
2. **No stack switching.** `logic/assembly/README.md`: an `asm fn` must restore `rsp`, calls nothing, and touches only its arguments. `compiler/backend/abi/ffi/README.md`: foreign code mustn't jump past a Rattle frame. So ratio is stackless (Rattle `async`).
3. **Unproved builds still need Bazel once,** to build the standard library's `.rti` files (`rattle/README.md`, "Building without proofs").
4. **Verified FFI is an axiom.** A program whose C code calls back into Rattle needs `proved = False`. ratio's C never calls back, so a later proved build can take the driver's contracts as axioms.

## Bugs and surprises

None of these are compiler bugs: the first compile of ratio needed only the fixes below, and every message named the fix.

7. **`#[derive(Drop)]` beside `impl Drop` is an overlap error.** Types are linear unless they derive `Drop`, so it is tempting to add the derive everywhere. A hand-written `impl Drop` already makes the type droppable, and the derive then conflicts with it ("this impl applies to some of the same types as ..."). The message could say to drop the derive.
8. **A program over a crate with `cc_deps` needs `cc_deps = []` itself,** tests included (`bazel/rules.bzl`, `_binary_impl`). The error says so.
9. **An outside Bazel module must not set `--@rules_rust//rust/toolchain/channel`.** Rattle's own `.bazelrc` does, but in another module `@rules_rust` isn't visible and Bazel refuses the flag. `tests/outside/.bazelrc` shows the right shape: no rules_rust flag at all.

## Kernel issues (not Rattle)

1. **An accept submitted while another accept on the same socket is being cancelled can miss its wakeup** (Linux 7.3.9, with or without `DEFER_TASKRUN`/`SINGLE_ISSUER`). If a connection arrives while the cancel is in flight, the new accept never completes; the connection stays in the backlog until the next arrival wakes an accept. If the cancel completes first, the new accept works. This fits io_uring arming accept with an exclusive wait, so the one wakeup goes to the dying request. Repro: push ACCEPT(a1); then in one submit push CANCEL(a1), ACCEPT(a2) and a CONNECT to the socket; a2 never completes. `timeout_cancels_an_op_in_flight` sleeps 5 ms after the timeout so it tests the listener rather than this race. Not yet reported to io-uring@vger.kernel.org.

## Limits found while planning proofs (not filed: covered by upstream's "Proving FFI" open question)

5. **Completion I/O can't lend memory under a verdict.** An FFI axiom covers only foreign code that touches its arguments' bytes during the call (`docs/THREAT_MODEL_DETAILS.md`, "With foreign code"). io_uring and IOCP write into buffers after the submitting call returns, so a proved build must copy through driver-owned memory. A logic-level notion of "memory lent to the OS until a completion" would remove the copy. This is worth raising upstream once ratio has numbers on what the copy costs.
6. **Plain atomics carry no facts.** `library/core/src/sync/atomic/plain.rt:25`. Even a lookup-table state machine on an `AtomicU8` needs a wrapper invariant and a proof by hand.
