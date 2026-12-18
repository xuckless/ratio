# Verifying ratio: the plan

ratio builds unproved today. Here is the order for proving it, cheapest first. `R` is Rattle's `rattle/` folder. Each stage is worth having alone.

## What shapes the plan

- **A plain atomic says nothing about its value** (`R/library/core/src/sync/atomic/plain.rt:25`). A fact about an atomic needs a wrapper with an `AtomicInvariant` and a proof by hand (ratio did this once for a task's state byte, then moved the state under a mutex). Copy `R/library/core/tests/threads/claim`.
- **A mutex fact is cheap when it lives on the content type** as a ghost field. See `R/tests/programs/keyed/oneshot`.
- **The kernel can't write into Rattle memory under a verdict.** An FFI axiom holds only for foreign code that touches its arguments' bytes during the call (`R/docs/THREAT_MODEL_DETAILS.md`, "With foreign code"). io_uring writes after `push` returns, so a proved build needs buffers the driver owns, copied in and out.
- **`Arc::from_raw` of an integer from `user_data` can't be proved.** Use a slab index plus a generation instead.
- **Mixing works:** `unproved = [modules]` leaves modules out of the proof, and a binary over C lists `axioms = ["ratio::sys::*"]`. A verdict needs every module proved.

## Stages

1. **Pure transitions. Done.** Everything here is proved by the default tactic, with no proof by hand, and `bazel build` refuses a mutation of each arm the clauses cover.
   - `src/lifecycle.rt`, tasks. `task` moves a task's state only through `next`. A wake on a live task always leaves it Scheduled or Notified (no lost wakeup), Done is final, only a Scheduled task can start, Notified + Pending requeues, `queues` is true exactly on entering Scheduled, and `encode` and `decode` agree.
   - `src/lifecycle.rt`, ops. `op` keeps an `OpPhase` and moves it only through `op_next`. Only a completion ends the kernel's hold on an op's memory, a completion comes only for an op the kernel holds, a future dropped in flight leaves the op Abandoned for the kernel, and an Abandoned op is never polled.
   - `src/steal.rt`. The victim index is in range, never the thief, and can't overflow; the thief takes the back half, at least one task of a non-empty queue.
   - What this doesn't cover yet: that the atomic and the mutex really hold what the functions return (stage 4), and that `complete`'s raw pointer names a live op (stage 2).
2. **Safe restructuring. Done.** No raw pointers are left outside the FFI calls in `sys` and `net`.
   - A slab instead of `into_raw` and `from_raw`. A stale or duplicate completion now finds nothing instead of being undefined behaviour. `src/slab.rt` is proved by the default tactic:
     - keys are never 0 (UNWATCHED) or u64::MAX (the driver's eventfd read);
     - a key's index and generation round-trip, and generations wrap within range;
     - `insert` and `take` can't overflow or index out of bounds.
   - `Timeout<F>` is a struct future, not a `poll_fn` closure.
   - The current worker is a reference in the thread-local, not a raw pointer (an `Rc` at first; stage 3 says why it became a leaked `&'static`).
   - Moved to the stages that use them, since they only pay off once `task` and `op` are proved:
     - the ghost invariant tying an op's phase to its fields goes to stage 3;
     - the keyed `Outcome` for `JoinHandle` (as in `R/tests/programs/keyed/oneshot`) goes to stage 5, where a spawned future's `ensures` would reach its handle.
3. **Driver axioms that are true. Done.** `sys`, `op`, `net` and `time` are proved, with the runtime functions they call (`submit`, `cancel`, the thread-local's accessor); `runtime` and `task` themselves wait for stage 4.
   - Each import is a `safe fn` with no clause. Rattle then assumes it is safe at any arguments, on any thread, and touches only what its references point to, during the call. `sys/driver.h` makes that true:
     - the driver owns all memory the kernel touches: `push` copies input in, `take` copies output out after the completion is reaped, and `reap` fills a `&mut [Done]`;
     - `addr` from Rattle is read only by CANCEL, and `offset` passes only for READ and WRITE, so no caller integer becomes a kernel address;
     - a driver is a generation-checked integer handle that only its opening thread can use or close; `notify` works anywhere, and after close it gives -EBADF under a lock instead of writing to a reused fd.
   - `driver_test.c` checks each promise, under ASan, UBSan and TSan: other threads' calls, made-up and stale handles, `take` before `reap`, oversized data, and `notify` racing `close`.
   - The imports promise nothing about their results, so the Rattle side checks them: `sys::count` clamps a count to its buffer (`ensures result ≤ limit`) and `sys::check` gives only non-negative `Ok`s. An op the driver refuses ends at once through a new `Refuse` event (`refused_was_unsubmitted`).
   - The cost of the copies doesn't show on the echo stress test (500 clients × 200 KB in 0.33 s, as before).
   - A thread-local's value must be proved not to panic when its thread ends. A worker's state reaches wakers, whose `drop` has no contract yet, and `ManuallyDrop` doesn't help: its contract still asks about its element's `drop` (ISSUES.md, 10). So the thread-local holds a leaked `&'static Local`, and each worker leaks its state once per `run`. Stage 5's waker contracts should let it go back to an `Rc`.
   - Struct layouts stay unchecked; `driver_test.c` guards them.
   - **Then the whole crate.** Proving `task` and `runtime` needed only bounds: each worker holds its own `Arc<Remote>` (looked up once, in `work`), `steal` checks its own index before asking `victim`, and `Driver::reap` promises `result ≤ length out`. `BUILD.bazel` has no `unproved` modules left. So under the driver's axioms ratio is memory safe and free of undefined behaviour, and its stated clauses hold. What isn't claimed yet: that it never panics. The `expect`s in `task::step` and `op::Inner::step` rest on the atomic and the mutex holding only states that `next` produced, which is stage 4.
4. **One queue, one poller (weeks, by hand). In progress.**
   - **Done: tasks.** A task's state is behind a `KeyedMutex<Lifecycle>` now, not an `AtomicU8`, so the state is a `lifecycle::State` and needs no decoding. `Lifecycle` keeps half of a ghost count (`std::algebra::Half`) and its invariant says the count mod 3 is `specs.holder` of the state: nobody (Idle, Done), a run queue (Scheduled) or the poller (Running, Notified). The other half, the turn, is with that holder: in `task::Queued` in a queue, then with `Queued::run` while it polls, or back in `Lifecycle.spare` while nobody may act. Each transition is one method (`wake`, `start`, `pend`, `finish`) that takes or gives the turn and advances both halves. Holding a turn with the right count shows which state the task is in, so `lifecycle::next` (now `ensures table { result ≡ specs.task_next state event }`) can't refuse, and each method is `panics_only_if { ⊥ }`. The default tactic proves all of it. Mutants caught: a wake that hands out an un-advanced turn, a pend that requeues without advancing, a start without advancing, a task created at count 0, a `run` that skips `start`, and a pend that drops the spare.
     - Earlier, a hand proof (`StateByte`, an atomic invariant `< 5`) showed the stored byte always decodes; the mutex made it unnecessary. A lock per transition costs nothing visible on the echo stress test (500 clients × 200 KB in 0.27–0.30 s).
     - `Queued` reaches `Task`, which reaches `Shared` and its queues of `Queued`, so a type with a ghost field sits on an `Arc` cycle: Rattle asks for an `impl Model` there, which shows contracts nothing. `Queued` keeps its own `Arc` of the lifecycle, since a clause can't reach it through `Task` (ISSUES.md, 11).
   - **Done: ops.** An op's `Inner` sits in a `KeyedMutex` and keeps two ghost counts. `user`'s other half is with the `Op` future, which advances it twice per poll and once at its drop, so `phase ≡ Abandoned` only with an odd count: a live `Op` can always Poll and Discard. `kernel`'s other half is in `spare` until submit, then in the worker's slab (`op::Submitted`) while the kernel holds the op, and `count kernel ≡ 1 ↔ kernel_holds phase`: a reap always finds the op InFlight or Abandoned. `lifecycle::op_next` now `ensures table { result ≡ specs.op_table phase event }`. `reap` and `discard` are `panics_only_if { ⊥ }`; `poll` calls `runtime::submit`, which may panic, so it proves its three steps with `prove!` instead. Mutants caught: a poll that flips the parity, a discard or reap that doesn't advance, a submit that hands out an unadvanced turn, a refusal that drops the turn, a spare from another pair, and deleting either invariant the `prove!`s rest on.
     - Changes this needed: `submit` pushes before it inserts into the slab, using the key `Slab::vacancy` names, so a refusal still holds the turn, and a full slab is a refusal (EAGAIN) instead of a panic. Polling a finished op gives its result again with no bytes, `(Finished, Poll) => Finished`, instead of panicking. The `Op` keeps its turn in an `Option` only so its destructor can take it (a destructor can't move a field out), and a poll that finds none, which nothing can do, gives EIO. The waker of a dropped op is now dropped after unlocking.
   - Then `run`'s `unreachable!` on the root task's output.
5. **Future contracts (optional).**
   - `timeout` and `JoinHandle` with `reaches` and `canceled` clauses, as in `R/tests/programs/{cancel,later/delays}`.
   - Liveness, such as "a wake leads to a poll", can't be stated yet.
