# Rattle issues met while building ratio

Each entry has what happened, a repro or a pointer, and whether it was filed upstream.

## Limits documented upstream (shaped the design, not filed)

1. **No io_uring, mmap or raw syscall in the library.** `docs/GUIDE.md`, "What is missing": `os::linux` has only some system calls. ratio puts its syscalls in a C driver (`sys/`) behind FFI.
2. **No stack switching.** `logic/assembly/README.md`: an `asm fn` must restore `rsp`, calls nothing, and touches only its arguments. `compiler/backend/abi/ffi/README.md`: foreign code mustn't jump past a Rattle frame. So ratio is stackless (Rattle `async`).
3. **Unproved builds still need Bazel once,** to build the standard library's `.rti` files (`rattle/README.md`, "Building without proofs").
4. **Verified FFI is an axiom.** A program whose C code calls back into Rattle needs `proved = False`. ratio's C never calls back, so a later proved build can take the driver's contracts as axioms.

## Bugs and surprises

## Limits found while planning proofs (not filed: covered by upstream's "Proving FFI" open question)

5. **Completion I/O can't lend memory under a verdict.** An FFI axiom covers only foreign code that touches its arguments' bytes during the call (`docs/THREAT_MODEL_DETAILS.md`, "With foreign code"). io_uring and IOCP write into buffers after the submitting call returns, so a proved build must copy through driver-owned memory. A logic-level notion of "memory lent to the OS until a completion" would remove the copy. This is worth raising upstream once ratio has numbers on what the copy costs.
6. **Plain atomics carry no facts.** `library/core/src/sync/atomic/plain.rt:25`. Even a lookup-table state machine on an `AtomicU8` needs a wrapper invariant and a proof by hand.
