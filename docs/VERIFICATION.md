# Verifying ratio: the plan

ratio builds unproved today. Here is the order for proving it, cheapest first. `R` is Rattle's `rattle/` folder. Each stage is worth having alone.

## What shapes the plan

- **A plain atomic says nothing about its value** (`R/library/core/src/sync/atomic/plain.rt:25`). A fact about a task's `AtomicU8` needs a wrapper with an `AtomicInvariant` and a proof by hand. Copy `R/library/core/tests/threads/claim`.
- **A mutex fact is cheap when it lives on the content type** as a ghost field. See `R/tests/programs/keyed/oneshot`.
- **The kernel can't write into Rattle memory under a verdict.** An FFI axiom holds only for foreign code that touches its arguments' bytes during the call (`R/docs/THREAT_MODEL_DETAILS.md`, "With foreign code"). io_uring writes after `push` returns, so a proved build needs buffers the driver owns, copied in and out.
- **`Arc::from_raw` of an integer from `user_data` can't be proved.** Use a slab index plus a generation instead.
- **Mixing works:** `unproved = [modules]` leaves modules out of the proof, and a binary over C lists `axioms = ["ratio::sys::*"]`. A verdict needs every module proved.

## Stages

1. **Pure transitions (days, mostly the default tactic).** *Task half done:* `src/lifecycle.rt` is proved, all by the default tactic, and `task` moves its `AtomicU8` only through it. Proved for every state and event: a wake on a live task always leaves it Scheduled or Notified (no lost wakeup), Done is final, only a Scheduled task can start, a Notified task that returns Pending is queued again, `queues` is true exactly on entering Scheduled, and `encode` and `decode` agree. A mutation of each arm the clauses cover is refused by `bazel build`. The op lifecycle and the steal arithmetic are next.
   - Turn task and op states into enums with a total `next(state, event) -> Option<state>`, which is still one arm per table row, plus `decode(u8)`.
   - Prove that DONE and Finished absorb every event, that START comes only from SCHEDULED, and that only an edge into SCHEDULED queues.
   - Add a ghost `0 < workers` so the steal arithmetic proves.
   - Leave `runtime`, `op`, `net`, `time` and `sys` unproved for now.
2. **Safe restructuring (about a week, no proofs by hand).**
   - Keyed `Outcome` for `JoinHandle`, as in oneshot.
   - A ghost invariant tying an op's `state` to its `hold`.
   - A slab instead of `into_raw` and `from_raw`, where a stale completion gives `None` instead of panicking.
   - `Timeout<F>` as a struct, not a `poll_fn` closure.
   - The current worker passed explicitly or held as `Arc`, with no raw thread-local pointer.
3. **Driver axioms that are true.**
   - The driver owns the I/O buffers: `push` copies in, `take` copies out, and `reap` fills a `&mut [Done]`.
   - Then write the contracts and prove `op`, `net` and `time`, which gives a verdict for I/O programs under `sys` axioms.
   - Struct layouts stay unchecked; `driver_test.c` guards them.
4. **One queue, one poller (weeks, by hand).**
   - A linear `Scheduled` token that queues hold and `run` consumes, which needs no proof.
   - Then the CAS race: an `AtomicInvariant` that hands out a per-task "turn" the way `claim` hands out its prize.
5. **Future contracts (optional).**
   - `timeout` and `JoinHandle` with `reaches` and `canceled` clauses, as in `R/tests/programs/{cancel,later/delays}`.
   - Liveness, such as "a wake leads to a poll", can't be stated yet.
