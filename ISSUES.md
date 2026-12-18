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

10. **`ManuallyDrop<T>`'s `drop` contract still depends on `T`'s.** Its `drop` does nothing and `drops_nothing` is true, but a thread local of type `ManuallyDrop<RefCell<Option<Rc<Local>>>>` gets a `drop_at_exit` goal that `grind_qf` refutes with a value of `T`. The `RefCell` clauses it would need to unfold aren't `unfoldable` outside core. So a thread local can't park a value whose `drop` might panic in a `ManuallyDrop`; ratio leaks a `&'static` instead (`src/runtime.rt`).
11. **A clause can't project through `Arc` into a type that is recursive through `Arc`.** In `struct Local { index: usize, shared: Arc<Shared>, ... }`, `ghost in_range: { index < length shared.workers }` is refused with "`.workers` projects from a record, but this has type `Rattle.std.contracts.sync-arc-Arc-Value types.runtime-Shared`". The same happens with `Arc<Task>` (`types.task-Task task-StateByte-Value`). Through `Arc<Flat>` with `struct Flat { x: u8 }`, or `Arc<Wrap<u8>>`, the same projection works. What `Shared` and `Task` have in common is that each reaches the other through an `Arc` (`Shared`'s queues hold `TaskRef`s, and `Task` holds `Arc<Shared>`). ratio looks its worker up once instead (`Local::own`), and keeps a task's lifecycle in an `Arc` of its own.
12. **A `thread_local!` can be read without panicking only in a `#![never_panics]` crate.** `LocalKey::try_with` is `#[never_panics]`, which asks the same of its bounds' methods, among them the `Declaration` impl that the macro writes in the caller's crate. Those take that crate's default, and an attribute such as `#[never_panics]` on the `static` is refused ("a contract can't be passed to a macro"). So in a crate without `#![never_panics]`, `try_with(|it| panics_only_if { ⊥ } { it.get() })` still leaves `try_with-allowed`, and `runtime::try_current` can't promise not to panic (`std/tests/threads/calm_locals` sets the crate mark).

   **Workaround tried, not enough:** a separate `#![never_panics]` crate holding the thread local proves its accessor, as `calm_locals` does. But it can't name the caller's type, and a static can't be generic, so it must hold a `&'static dyn Any`, and `<&dyn Any>::downcast_ref` is `#[partial]` with no panic clause (`core/src/any.rt`; the `UnknownRef::downcast` under it is proved by hand). So `try_current` still has a goal. A `panics_only_if { ⊥ }` on `downcast_ref`, or a way to mark a module or a macro's output `#[never_panics]`, would unblock it.

## Kernel issues (not Rattle)

1. **An accept submitted while another accept on the same socket is being cancelled can miss its wakeup** (Linux 7.3.9, with or without `DEFER_TASKRUN`/`SINGLE_ISSUER`). Repro: push ACCEPT(a1) and submit; then in one submit push CANCEL(a1), ACCEPT(a2) and a loopback CONNECT to the socket. a1 ends with -ECANCELED, the connect succeeds, and a2 never completes; the connection waits in the backlog until another arrives. If the connect comes after the cancel's completion, a2 works, and so does arming a2 during the cancel. So the connection's wakeup reaches a1 before its teardown, and a1 dies without passing it on: io_uring waits for accept exclusively. Making the listener O_NONBLOCK doesn't help: io_uring arms the wait anyway.

   **Worked around:** ACCEPT is sent with `IORING_ACCEPT_DONTWAIT` (Linux 6.10+) and returns -EAGAIN at once, and `TcpListener::accept` then waits on READABLE, a non-exclusive `POLL_ADD`. Every waiter wakes, so a cancelled one can't swallow the wakeup. `driver_test` runs the race as a regression row. Reported as [axboe/liburing#1704](https://github.com/axboe/liburing/issues/1704).
