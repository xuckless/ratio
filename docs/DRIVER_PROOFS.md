# Proving the C driver with Frama-C

The Rattle side of ratio rests on axioms about the C driver (`src/sys.rt`, [VERIFICATION.md](VERIFICATION.md) stages 3
and 6). This page says what Frama-C/WP proves of `sys/common.c`, the bookkeeping every backend shares, what the proof
assumes, how each proof was checked to mean something, and what is left. It states only results that were run.

```sh
make -C sys prove           # every goal of PROVE_FCT; fails on any timeout or unknown
make -C sys prove-vacuity   # each proved function's requires must be satisfiable
```

Both run Frama-C 33.0 with Alt-Ergo 2.6.2, as in the `framac/frama-c:33.0` image; the `prove` job of
`.github/workflows/driver.yml` runs both in that image on each push to `sys/`. WP checks every contract and, with
`-wp-rte`, every memory access, signed overflow, shift and cast: 60 s a goal, six goals at once, 1.5 GB a prover, no
cache, so every run proves every goal again. To run it locally in the same image:

```sh
podman run --rm -v "$PWD":/w:Z -w /w --user root -e HOME=/root -e OPAMROOT=/home/opam/.opam \
    docker.io/framac/frama-c:33.0 sh -c 'why3 config detect && make -C sys prove prove-vacuity'
```

**No Z3, and only sound provers count.** Z3 4.16 under Why3 1.8.2 proves false goals: an earlier "276 of 276" for
this file leaned on it and was withdrawn. The repro is [sys/proof/z3_unsound_repro.c](../sys/proof/z3_unsound_repro.c),
the account is in [ISSUES.md](../ISSUES.md), "Proof tool issues (not Rattle)". Alt-Ergo 2.6.2 rejects every false
goal of that repro.

## Stage 0: what is proved

**268 of 268 goals, Alt-Ergo only, 15 functions.** All still prove at a 20 s timeout, a third of the pinned 60 s,
and none proves `\false` at its entry (below).

| Function | Proved |
|---|---|
| `owned` | A handle names a driver only if it is non-negative, its slot is below 1024, its generation is the slot's and the calling thread owns the slot. The result is that slot's driver or NULL, so a stale, forged or foreign handle gives NULL. |
| `ratio_driver_notify` | A dead handle gives -EBADF; otherwise the result is at most 0. |
| `ratio_driver_take` | What `ratio_driver_take_msg`'s contract gives (trusted, below), with no message: on success the op's completion had been reaped (FREED: the kernel is done with its bytes), its slot is free afterwards, and at most `out_len` bytes were written. |
| `held_of` | The slot of op `user` exactly when one holds it: index in range, bytes present and all 64 bits of the user equal, so a stale user with the same low bits misses. |
| `lent_of` | The lent entry of `id` exactly when the id's index, driver slot and serial are all that entry's: an id of another driver, an old serial or a free entry gives NULL. |
| `release` | Frees a held slot: its lent buffer goes back to LENT, or the driver's own buffer back to the pool. Nothing else changes, and the invariant holds after. |
| `reaped` | Marks the op FREED with its result and flags, touching only those three fields of its own slot. |
| `arrived` | The bytes an op's call wrote: at most its buffer, 0 for an input op or an error. |
| `ratio_buf_bytes` | The pointer is never NULL; a lease with a pointer gives that pointer and its size, anything else length 0. This is the C half of the `lent_bytes` axiom in `src/sys.rt`. |
| `class_of` | The pool class of `len` is below `CLASSES` and its buffers hold `len` bytes. |
| `any_driver_fd`, `keep_driver_fd`, `mark_driver_fds`, `driver_fd`, `self` | The bitmap of the drivers' own fds and the thread id, as their contracts say. |

Each keeps the invariant, so each is proved for any state the others leave:

- `table_ok`: each of the 1024 handle slots is free or holds a driver whose state is sound, in its own slot, under a
  generation in 1 ..= INT32_MAX; two live drivers share no memory, and none overlaps the table or its lock.
- `SHARED_OK(d)`, a driver's state:
  - **shape**: the held and lent tables are valid, apart from the driver and from each other, within their caps; the
    slot is below 1024, the serial within its range, and the free list's head in the lent table;
  - **each held slot** in use is op `user`'s own (`(uint32_t)user` is its index), with a known opcode, a phase, a
    length at most `RATIO_MAX_DATA` with its opcode's head, and bytes valid for that size outside every table;
  - **each lent entry** in use has a serial in its range, a size at most `RATIO_MAX_DATA` and bytes of its own;
  - **links**: a lent buffer is HELD exactly while the held slot of its op names it, and that slot names it back.
    So no two ops share a lent buffer, and `release` can make one LENT again knowing no other op has it.

So, of the axioms Rattle assumes, stage 0 proves: a stale handle or lease id is refused, never reaching another
driver's or another serial's buffer; a lent buffer belongs to at most one op; and a lease's bytes are its own.

## How the proofs were checked

A proof can pass for the wrong reason. Each claim above passed three checks:

1. **Vacuity.** `make prove-vacuity` puts `assert \false` first in each proved function and runs WP on it. All 15
   must fail, and do (0 of 15 proved). A proved probe would mean that function's requires are contradictory under
   WP's memory model, and its proofs empty. One was: kept as a plain value, as WP keeps a global whose address C
   never takes, the handle table made every live driver contradictory, and `owned` without its generation check
   still "proved". `-wp-alias-vars=table` fixed it (ISSUES.md, "Proof tool issues", 2).
2. **Mutants.** Each row below is one change to `common.c`, proved with the same flags. Every one must fail some
   goal; a mutant that still proves is a hole in the contract.
3. **Behaviour.** No refactor below changes what the driver does: `make -C sys test`, the fuzzer (150 s each on
   io_uring and on epoll, ASan and UBSan) and `bazel test //:driver_test //:ratio_test` pass.

21 mutants, each run with `make prove PROVE_FCT=<function>`. 19 are killed; one is equivalent and one survives,
both explained below. "Fails" names the goals Alt-Ergo couldn't prove; an `assert` there is a hint that restates the
clause at the point it must hold, so its failing is the clause's.

| Mutant | Function | Change | Fails |
|---|---|---|---|
| `lent_serial` | `lent_of` | drop the serial check | ensures (11/12) |
| `lent_slot` | `lent_of` | drop the driver-slot check | ensures (11/12) |
| `lent_phase` | `lent_of` | accept an UNLENT entry | ensures (11/12) |
| `lent_bound` | `lent_of` | `index > cap` for `index >= cap` | two memory accesses, ensures (11/14) |
| `owned_generation` | `owned` | drop the generation check | the generation assert (22/23) |
| `owned_owner` | `owned` | accept any nonzero owner | the owner assert (19/20) |
| `owned_slot` | `owned` | drop the slot bound | an index bound (23/24) |
| `notify_generation` | `ratio_driver_notify` | drop the generation check | ensures (18/19) |
| `notify_slot` | `ratio_driver_notify` | drop the slot bound | an index bound, an assert (19/21) |
| `held_user` | `held_of` | drop the full-user compare | ensures (9/10) |
| `held_bound` | `held_of` | `index <= cap` | two memory accesses, ensures (10/13) |
| `held_free` | `held_of` | accept a free slot (NULL bytes) | ensures (9/10) |
| `release_phase` | `release` | a lent buffer back to UNLENT, not LENT | ensures, an assert (47/49) |
| `reaped_phase` | `reaped` | mark the op IN_OS, not FREED | ensures (34/35) |
| `reaped_result` | `reaped` | record `result + 1` | ensures, a signed overflow (34/36) |
| `arrived_cap` | `arrived` | don't cap at the buffer's length | ensures (8/10) |
| `arrived_output` | `arrived` | count an input op's result | ensures (11/12) |
| `class_off_by_one` | `class_of` | one class higher | ensures (13/14) |
| `take_len` | `ratio_driver_take` | pass `out_len + 1` | requires, assigns, ensures (8/11) |
| `class_small` | `class_of` | `len < 32` for `len <= 32` | rejected (12/14), but **equivalent**: at 32 the clz path gives class 0 too. WP rejects it only because the clz contract's second special case starts at 64. |
| `release_class` | `release` | give a buffer back as `class_of(len)`, without its head | **survives** (48/48): `unpool` is trusted and its contract doesn't tie a buffer to the class it came from. The typed pool (step 2 below) records each buffer's class, which kills it. |

`class_of` is proved to fit `len`, not to give the smallest class that does: a larger class wastes memory but is
safe, so the contract doesn't say more.

## What is assumed

Each assumption is written in the code next to what it covers.

| Assumption | Where | Why |
|---|---|---|
| Threads don't race: atomics are plain reads and writes | `sys/proof/proof.h` | WP has no concurrency model. The table lock, cross-thread notify, the returned-lease stack and IOCP's epochs are checked by TSan and `driver_test`; GenMC is the plan for them. |
| `take_returns` keeps `table_ok`, touching only the slot's return stack and its driver's lent table | contract in `common.c` | It takes the stack other threads push returned leases onto, by an atomic exchange. |
| `pooled` and `unpool` keep `SHARED_OK` and give a buffer of the class's size | contracts in `common.c` | Their spare list is linked through the buffers' own first bytes, a cast WP's typed model refuses (removed in step 2 below). ASan and the fuzzer check them. |
| `ratio_driver_take_msg` meets its contract | `common.c` | Its last 10 goals, about the copy and the message write, time out; step 3 below proves it. `ratio_driver_take` is proved on it. |
| `backend_notify` keeps the driver and gives at most 0 | `common.c` | A write to the backend's own fd or port. |
| `__builtin_clzll(x)` counts leading zeros | `sys/proof/proof.h` | A compiler builtin. Two of its ensures are special cases of the first (`x < 2^26 ⇒ ≥ 38`, `x ≥ 64 ⇒ ≤ 57`), stated because no prover relates powers of two across a variable shift. |
| `ids_left`: the thread-id counter is below 2^64 - 1 | `common.c` | Each new thread takes the next id; 2^64 threads don't happen. |
| Unsigned `char`, LP64 | `sys/proof/machdep.yaml` | WP's typed model would treat `char *` and `uint8_t *` as distinct types; the driver handles bytes only as `uint8_t`. |

## Refactors made for the proof

None changes behaviour (point 3 above).

- **`release` clears a slot by `held->bytes = NULL`**, not by zeroing the struct. A free slot was already defined by
  its NULL bytes, and every reader checks that first.
- **The lent id's fields are written with `%` and `/`** (`ID_INDEX`, `ID_SLOT`, `ID_SERIAL`, `LENT_ID`), not shifts and
  masks. The divisors are powers of two, so compilers emit the same code; Alt-Ergo can't relate the bitwise form to
  the arithmetic one the invariant uses.
- **`owned` and `ratio_driver_notify` read the generation as `handle / 2^32`**, the same value as the shift.
- **`class_of` names its leading-zero count** and asserts the bound it relies on.
- **`DRIVERS` moved to `common.h`**, so the invariant can name it.
- **`SHARED_OK` is a macro of four conjuncts**, and `held_ok` and `lent_ok` are macros over each entry's value: the
  prover then has each part as a hypothesis of its own, and matches a write against the very term the invariant reads.

## What is left

In the order it will be done:

1. **`push` as a table.** A per-opcode row read by small checkers (user, opcode, length, address, flags), each with a
   contract, proving CONTRACT.md's exact error for NOTIFY_USER, TAGGED, user 0, an oversized length and a bad
   `ratio_addr`. As one function, its goal generation alone ran out of memory above 8 GB.
2. **Typed pool and head nodes**, so `pooled`, `unpool` and `write_msg` need no cast and lose their trusted contracts.
3. **`take_msg` copies at most `min(out_len, arrived)`**, and `arrived` is at most the held length, so a take never
   leaks an earlier op's bytes.
4. **The lent buffer's lifecycle**: `ratio_buf_free` gives -EBUSY while the OS has the buffer, and
   `ratio_buf_return`'s path (driver 2.4), on the links invariant proved here.
5. **`socket.c`'s bounds**: `to_sockaddr`, `from_sockaddr` and `from_control`, whose contracts are trusted today.
6. **An Eva pass** over `common.c` and `socket.c` for run-time errors in the functions WP doesn't reach.

Not planned for WP: `uring.c`, `epoll.c`, `kqueue.c` and `iocp.c` talk to the kernel through structs that would need
modelling first, and the concurrent parts are a model checker's (GenMC), not WP's.
