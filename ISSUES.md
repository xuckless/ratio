# Rattle issues met while building ratio

Each entry has what happened, a repro or a pointer, and whether it was filed upstream.

## Limits documented upstream (shaped the design, not filed)

1. **No io_uring, mmap or raw syscall in the library.** `docs/GUIDE.md`, "What is missing": `os::linux` has only some system calls. ratio puts its syscalls in a C driver (`sys/`) behind FFI.
2. **No stack switching.** `logic/assembly/README.md`: an `asm fn` must restore `rsp`, calls nothing, and touches only its arguments. `compiler/backend/abi/ffi/README.md`: foreign code mustn't jump past a Rattle frame. So ratio is stackless (Rattle `async`).
3. **Unproved builds still need Bazel once,** to build the standard library's `.rti` files (`rattle/README.md`, "Building without proofs").
4. **Verified FFI is an axiom.** A program whose C code calls back into Rattle needs `proved = False`. ratio's C never calls back, so a later proved build can take the driver's contracts as axioms.

## Bugs and surprises
