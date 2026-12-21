# Proving the C driver with Frama-C

The Rattle side of ratio rests on axioms about the C driver (`src/sys.rt`, [VERIFICATION.md](VERIFICATION.md) stages 3
and 6). This page says what Frama-C/WP proves of `sys/common.c`, the bookkeeping every backend shares, and of
`sys/socket.c`'s address and control-message moves, what the proof
assumes, how each proof was checked to mean something, and what is left. It states only results that were run.

```sh
make -C sys prove           # every goal of the proved functions; fails on any timeout or unknown
make -C sys prove-vacuity   # each proved function's requires must be satisfiable
make -C sys mutants         # each mutant of sys/proof/mutants.tsv must fail its proof
```

All three run Frama-C 33.0 with Alt-Ergo 2.6.2, as in the `framac/frama-c:33.0` image; the `prove` job of
`.github/workflows/driver.yml` runs the first two in that image on each push to `sys/`. WP checks every contract and,
with `-wp-rte`, every memory access, signed overflow, shift and cast: 60 s a goal, six goals at once, 1.5 GB a prover,
no cache, so every run proves every goal again. Locally, `sys/proof/box.sh` runs a command in the same image, with
`sys/` mounted and the container capped at `BOX_MEM` (10G) in a systemd scope, so a prover that runs away is killed,
not the machine:

```sh
cd sys && proof/box.sh make prove prove-vacuity mutants
```

`make prove` runs WP five times, four over `common.c`, each but the last on its own list of functions in
`sys/Makefile`:
`PROVE_FCT` in WP's Typed model, `PROVE_BYTES_FCT` in its Bytes model (the functions that move structs in and out of
bytes, which the Typed model refuses), and `PROVE_SPLIT_FCT` in the Typed model with `-wp-split`, one goal per path
and conjunct, for a function whose whole goals are too large for Alt-Ergo. The fourth proves the file's lemmas, which
a run limited to some functions leaves out. The fifth, `PROVE_SOCKET_FCT`, is `socket.c`'s, in the Bytes model
([stage 4](#stage-4-socketcs-bounds)). `make mutants` (`sys/proof/mutants.sh`)
copies `sys/` once per row of `sys/proof/mutants.tsv`, applies that row's change to `common.c`, `socket.c` or a proof
header, and proves that one function, `MUTANTS_PAR` mutants at once; a row's function written `bytes:f`, `split:f` or
`socket:f` is proved in that run. It
fails if a verdict differs from the row's expected one, or a row's pattern isn't found exactly once.

**No Z3, and only sound provers count.** Z3 4.16 under Why3 1.8.2 proves false goals: an earlier "276 of 276" for
this file leaned on it and was withdrawn. The repro is [sys/proof/z3_unsound_repro.c](../sys/proof/z3_unsound_repro.c),
the account is in [ISSUES.md](../ISSUES.md), "Proof tool issues (not Rattle)". Alt-Ergo 2.6.2 rejects every false
goal of that repro.

## Status

Every function of the driver's C files, and what checks it. **Proved**: WP proves its contract and, with `-wp-rte`,
every memory access, overflow and cast in it, for any state its requires allow (the model in brackets: Typed, Bytes,
or Typed split). **Trusted**: its contract is assumed, for the reason given ([What is assumed](#what-is-assumed)).
**Eva**: no contract, but in the Eva run of [stage 5](#stage-5-eva), whose alarms there are each explained. **None**:
not checked by either; tests, the fuzzer under ASan and UBSan, and GenMC where named, are all that check it.

### common.c

| Function | State | Why |
|---|---|---|
| `class_of`, `any_driver_fd`, `keep_driver_fd`, `mark_driver_fds`, `self`, `owned`, `driver_fd`, `held_of`, `lent_of`, `release`, `reaped`, `arrived` | proved (Typed) | Stage 0. |
| `ratio_driver_notify`, `ratio_buf_bytes`, `ratio_driver_take`, `ratio_driver_take_msg`, `take_held` | proved (Typed) | Stages 0 and 2. |
| `check_opcode`, `check_user`, `check_len`, `check_path`, `check_flags`, `push`, `hold` | proved (Typed) | Stage 1. |
| `check_addr`, `fill`, `write_msg` | proved (Bytes) | Stages 1 and 2: they move structs in and out of bytes. |
| `enqueue` | proved (split) | Stage 1. |
| `pooled`, `unpool`, `lend`, `lend_out`, `unlend`, `ratio_buf_free`, `ratio_driver_take_buf`, `ratio_driver_take_buf_msg`, `free_returns`, `shut`, `destroy`, `ratio_driver_close` | proved (Typed) | Stages 2 and 3. |
| `free_lent`, `ratio_buf_alloc`, `take_buf_held`, `drain_closed` | proved (split) | Stage 3. |
| `held_slot`, `lent_room` | trusted, Eva | They grow a table with `realloc`, which WP doesn't follow. |
| `take_returns` | trusted, Eva | Its drain is `free_returns`', proved; what keeps every other driver's invariant is a frame Alt-Ergo couldn't follow in time. Other threads' pushes are GenMC's (`returns.c`). |
| `ratio_buf_return` | Eva, GenMC | Another thread's push onto a driver's return stack: a compare-and-swap loop, which WP's sequential model can't follow. |
| `ratio_driver_open` | Eva | Its table stores were never put under contract: the proved functions assume what open sets up (`table_ok`). |
| `ratio_driver_push`, `ratio_driver_push_buf` | Eva | `owned`, then `push`: both proved, the wrappers not. |
| `push_now`, `ratio_driver_drain` | Eva | Drain loops over waits and reaps of the backend, which have no contract. |
| `lock_table`, `unlock_table` | Eva | A pthread mutex (an SRW lock on Windows): threads are TSan's, GenMC's and the tests'. |

### socket.c

| Function | State | Why |
|---|---|---|
| `to_sockaddr`, `from_sockaddr`, `add_control`, `to_control`, `from_control` | proved (Bytes) | Stage 4, the Linux build with glibc. |
| `to_control`, `from_control` under `_WIN32` | none | Windows' two stubs: no control messages. |
| `__cmsg_nxthdr` (glibc's, in `sys/proof/include`) | proved (Bytes) | Stage 4, with two trusted facts of arithmetic. |
| `sockets_ready`, `open_socket`, `addr_in`, `kept`, `listen_on`, `ratio_listen`, `ratio_listen_shared`, `ratio_socket`, `ratio_bind_datagram`, `ratio_connect_datagram`, `ratio_local_addr`, `ratio_tcp_listen`, `ratio_tcp_socket`, `ratio_local_port`, `ratio_set_option`, `ratio_pin_thread` | Eva | Blocking calls to the OS, which hand it what the proved functions build; Frama-C's libc specifies the calls. |
| `ratio_pin_thread` on other OSes, `sockets_ready` under `_WIN32` | none | Not the Linux build. |

### posix.c, version.c

| Function | State | Why |
|---|---|---|
| `error_of` (Linux), `ratio_close`, `ratio_clock_ns`, `open_flags`, `file_op`, `ratio_driver_version` | Eva | Thin calls to libc, or arithmetic. |
| `error_of` (the BSDs' table) | none | Not the Linux build. |

### The backends

| File | Functions | State | Why |
|---|---|---|---|
| `uring.c` | `sys_setup`, `sys_enter`, `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `free_sqes`, `next_sqe`, `submit`, `resend`, `ratio_driver_wait`, `ratio_driver_wait_min`, `ratio_driver_reap`, `ratio_test_uring_features` | none; the ring's atomics GenMC's (`ring.c`, `wake.c`) | It talks to the kernel through rings the kernel writes into shared memory (`mmap` of `io_uring_setup`'s fd), which neither WP nor Eva can model without a model of io_uring first. Its hooks' contracts in `common.c` are trusted. |
| `epoll.c` | `ep`, `finish`, `drop`, `time_op`, `untime`, `arm`, `watch`, `nonblocking`, `result`, `msghdr_of`, `received`, `attempt`, `attempt_run`, `cancel`, `ready`, `ep_open`, `ep_close`, `ep_notify`, `ep_room`, `ep_queue`, `ep_wait_min`, `ep_reap`, `backend`, `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `ratio_driver_wait`, `ratio_driver_wait_min`, `ratio_driver_reap`, `ratio_test_unchoose` | none | Frama-C's libc has no `epoll`, `eventfd` or `timerfd`; not attempted. |
| `kqueue.c` | `driver`, `kq`, `finish`, `drop`, `flush`, `arm`, `watch`, `nonblocking`, `result`, `attempt`, `cancel`, `dispatch`, `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `ratio_driver_wait`, `ratio_driver_wait_min`, `ratio_driver_reap` | none | macOS and the BSDs; Frama-C's libc has no `kqueue`. |
| `iocp.c` | every function | none; the router's protocol GenMC's model (`routing.c`) | Windows. |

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
| `release` | Frees a held slot: its lent buffer goes back to LENT, or the driver's own buffer back to the pool (since stage 3, back to its caller). Nothing else changes, and the invariant holds after. |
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

## Stage 1: push's checks

**25 functions, 1459 goals, Alt-Ergo only**: 423 in the Typed model, 94 in the Bytes model and 942 split (below).
All prove at a 20 s timeout, the slowest in 14.5 s; none proves `\false` at its entry.

`push` is a table and small checkers now. `KINDS` in `common.c` has one row per kind of data (`enum data`, which
`OPCODES` gives each opcode): which way the data goes (none, in, out), the tail an input carries after its payload
(SENDTO's `ratio_addr`, SENDMSG's `ratio_dgram`), the one length an input may have (CONNECT's 120 bytes, TIMEOUT's 16),
the room an output gets whatever `op->len` (STATX's 256), and whether a lent buffer may carry it. `ratio_driver_take_buf`
reads the same `plain` column. Each checker gives 0 or the error that refuses the op, and `push` applies them in
CONTRACT.md's order:

| Function | Proved |
|---|---|
| `check_opcode` | -EBADF for an op on one of the driver's own fds; -EINVAL exactly when the fd is fine and the opcode is unknown; on 0, a CLOSE's fd is no live driver's and none a backend keeps. |
| `check_user` | -EINVAL exactly for `NOTIFY_USER`, a tagged user, or, for an op with data, user 0 or one whose low 32 bits are at least `RATIO_MAX_HELD`. |
| `check_len` | The op's held length exactly when it is valid (`len_ok`): a lent buffer only for plain bytes, data no shorter than its tail, a payload within `RATIO_MAX_DATA` with its head, an exact length where the row has one, no input from NULL. The length is `op_len`, the spec's own: the lent buffer's `data_len`, STATX's room, an output's `op->len`, an input's data less its tail. Otherwise -EINVAL. |
| `check_path` | 0 exactly for OPENAT's path of 1 ..= 4096 bytes whose only NUL is its last (`path_ok`). |
| `check_flags` | 0 exactly for OPENAT's known flags that read or write, making or cutting only with a write (`flags_ok`). |
| `check_addr` (Bytes) | The address, read out of the data into a `struct ratio_addr`, refused with -EAFNOSUPPORT when its family is none of INET, INET6, UNIX (a SENDMSG's NONE excepted: no destination), and with -EINVAL for a Unix path over `UNIX_PATH` (108; 104 on the BSDs); on 0, the sockaddr's length is 1 ..= 128 and the control messages' at most 240. |
| `push` | Keeps `SHARED_OK`; gives only CONTRACT.md's errors (0, -EBADF, -EINVAL, -EAFNOSUPPORT, -EOPNOTSUPP, -ENOMEM, -EEXIST, -ENOENT, -EBUSY); an unknown opcode, a reserved user, a length `check_len` refuses, and a bad OPENAT path or flags each give -EINVAL, or -EBADF from the fd check before; user 0 or an out-of-range user on an op with data gives one of those or the address's error, which comes before it in CONTRACT.md's order; on 0, none of these holds, and an op with data holds its slot, IN_OS. |
| `enqueue` (split) | What `push` does once its checks pass: the held slot (-ENOMEM, -EEXIST), the lent buffer (-ENOENT, -EBUSY, -EINVAL past its size), the backend's room, then the bytes. Keeps `SHARED_OK`; on 0 the op with data holds its slot, IN_OS. |
| `hold` | Records the op's held bytes in its free slot and its lent buffer as HELD: `release` undone. Keeps `SHARED_OK`, links included. |
| `fill` (Bytes) | Writes the held bytes only: CONNECT's sockaddr, a datagram op's head and an input's payload, within `msg + len` bytes. |

`enqueue`, `hold` and `fill` each have one caller and exist for the proof: as one function `push`'s goals ran out of
memory above 8 GB, and the Typed model can't write a head into bytes. `held_slot` is apart for the same reason (its
contract is trusted, below).

The bad-address clauses are proved over the `struct ratio_addr` that `check_addr` copies out of the caller's bytes. The
copy itself, bytes to struct, is `memcpy`'s: WP proves nothing about which struct a run of bytes is, in either model.

## Stage 2: the typed pool, and take

**30 functions, 1635 goals, Alt-Ergo only**: 568 in the Typed model, 125 in the Bytes model and 942 split. All
prove at a 20 s timeout, the slowest in 17 s; none proves `\false` at its entry.

### The pool

The spare buffers were a list linked through each buffer's first bytes, a cast WP's Typed model refuses, so `pooled`
and `unpool` were trusted. Now each class has a stack of `SPARES` (256) pointers in the driver (class k's from
`spare[k * SPARES]`, `spares[k]` of them),
and every buffer the pool gives out is a whole `malloc` block whose length names its class: `block(p, k)` says
`\offset(p) == 0` and `\block_length(p) == 2^(MIN_SHIFT + k)`. The held slot and the lent entry record the class
(`class`), and the invariant ties it to the bytes:

- a held slot with the driver's own bytes (`lent` 0) holds a block of its `class`, at least its `held_size`, all of it
  the driver's to write (`buf_in` over the whole block);
- a lent entry in use holds a block of its `class`, at least its `size`, likewise;
- each of class k's first `spares[k]` entries is a block of class k, the driver's to write, and `spares[k]` is at most
  `SPARES`.

| Function | Proved |
|---|---|
| `pooled` | Keeps `SHARED_OK`; gives NULL or a block of class k outside the driver's struct and tables. |
| `unpool` | Takes only a block of class k outside the driver's struct and tables, and keeps `SHARED_OK`: kept on the stack while it has room and the pool is under `SPARE_BYTES`, else freed. |

The pool takes a slot's bytes back as the class the slot recorded (`release`, and since stage 3 `take_held`), so the
stage 0 mutant `release_class`, which gave them back as `class_of(len)` without the head, is killed now: that class's
blocks are smaller.

### Take

`ratio_driver_take_msg` is proved now, so a take never leaks an earlier op's bytes. Its work once the owner is known is
`take_held`, apart for the proof: with the handle table out of its goals, the copy and the message write fit Alt-Ergo.

| Function | Proved |
|---|---|
| `take_held` | -ENOENT exactly when no slot holds `user`, -EBUSY exactly when the OS still has its bytes, else at least 0. It writes no more of `out` than `took_of`: `min(out_len, arrived)` of a reaped op, nothing otherwise. The result is that count (0 for a NULL `out`), each byte copied is the op's own, after its head, and the slot is free after. Keeps `SHARED_OK`, and the table's entry for the driver. |
| `ratio_driver_take_msg` | The same for a handle the calling thread owns, -EBADF for a dead one. Its `assigns` names `out[0 .. took - 1]`: the bytes past what the op's call wrote, an earlier op's in a reused buffer, never leave the driver. |
| `arrived` | What the op's call wrote, `arrived_of`: an output op's positive result, at most its held length. |
| `write_msg` (Bytes) | Writes the caller's message only within `msg_len`, and only when it has room for the opcode's whole report. |
| `owned` | Also: the driver it gives keeps `SHARED_OK`, is apart from the handle table and is the slot's; the handle was live at the call, with that driver; and every held slot that still holds is as it was. |

## Stage 3: freeing a lent buffer

**44 functions, 2606 goals, Alt-Ergo only**: 882 in the Typed model, 125 in the Bytes model, 1596 split (`enqueue`,
`free_lent`, `ratio_buf_alloc`, `take_buf_held` and `drain_closed`) and 3 lemmas. Every goal proves at the pinned
60 s, the slowest in 15.5 s (`hold`'s assert that every held slot keeps its invariant); none proves `\false` at its
entry. Row 10 added close (`ratio_driver_close`, `shut`, `drain_closed`, `destroy`).

Alt-Ergo's times vary between runs of one goal, and grow when six hard goals run at once, as in `make prove`: a goal
of about 20 s alone can time out at 60 s in the full run. Stage 3 at row 9 had such a goal, `free_returns`' assert
that no id became lent, 21 s in the run recorded then and a timeout in one run of three since. Row 10 fixed it (two
hints, under "Refactors"), and each goal whose time was near 20 s alone was made smaller until the full runs, three
of them, all passed. Alt-Ergo is also sensitive to the order of clauses: `unpool`'s `SHARED_OK` ensures takes 9 s with
the lent frame stated before it and 24 s after.

A lent buffer's entry moves through UNLENT, LENT and HELD (CONTRACT.md §6). Each row below is one transition, and the
function that makes it; a row is proved when that function's contract is. Stage 3 proves the free rows: a buffer the
OS still has is never freed. It also proves row 1: a new buffer's id names it (`lends`), under the driver's next
serial, whether `ratio_buf_alloc` made it or `take_buf` lent an op's own bytes; and row 4: `take_buf` gives a reaped
op's lent buffer back LENT under the id it had.

| Row | From | Event | To | Function | Proved |
|---|---|---|---|---|---|
| 1 | UNLENT | `ratio_buf_alloc`, or `take_buf` of the driver's own bytes | LENT, under the next serial | `lend`, `lend_out`, `ratio_buf_alloc`, `take_buf_held` | stage 3 |
| 2 | LENT | `push_buf` | HELD by the op | `hold` | stage 1 |
| 3 | HELD, its op reaped | `take` | LENT | `release` | stage 0 |
| 4 | HELD, its op reaped | `take_buf` | LENT, the same id | `take_buf_held` (`release`, `lend_out`) | stage 3 |
| 5 | LENT | `ratio_buf_free` | UNLENT, its block back to the pool | `free_lent`, `unlend`, `unpool` | stage 3 |
| 6 | HELD, its op reaped | `ratio_buf_free` | UNLENT, the op's slot freed first (row 3) | `free_lent` | stage 3 |
| 7 | HELD, the OS has it | `ratio_buf_free` | HELD, -EBUSY, nothing changed | `free_lent` | stage 3 |
| 8 | UNLENT, or an id of another driver or serial | `ratio_buf_free` | -ENOENT, nothing changed | `free_lent` (`lent_of`, stage 0) | stage 3 |
| 9 | any | `ratio_buf_return` off the owner's thread | on the slot's return stack; the owner's next call frees it as rows 5 to 8, dropping it on an error | `ratio_buf_return`, `take_returns`, `free_returns` | GenMC (`returns.c`) for the push; the drain, `free_returns`, in stage 3 ([below](#row-9-the-return-stack)); `take_returns`' table_ok is trusted |
| 10 | any | `ratio_driver_close` | LENT and HELD-in-the-OS bytes leak (CONTRACT.md §11), reaped ones are freed | `ratio_driver_close`, `shut`, `destroy` | stage 3 ([below](#row-10-close)), but not that no block is freed twice ([What is left](#what-is-left), 2) |

| Function | Proved |
|---|---|
| `free_lent` | -ENOENT exactly when `id` names no lent buffer of the driver (`lends`), -EBUSY exactly when it does and its op's slot is not FREED (`busy`), else 0 with the entry UNLENT at the head of the free list. Keeps `SHARED_OK`, and every held slot that still holds is as it was. |
| `unlend` | A LENT entry back on the free list, UNLENT, no other entry changed; keeps `SHARED_OK` (no held slot names a LENT entry, by the links). |
| `ratio_buf_free` | The same through a live handle, -EBADF for a dead one; on -EBUSY the buffer is still HELD by an op the OS has. |
| `lend` | The free list's head, UNLENT before, is LENT after, with the bytes, size and class given and the next serial (`old % LENT_SERIALS + 1`), so `lends` holds of its id; no other entry changes, nor any held slot. Keeps `SHARED_OK`. |
| `lend_out` | Writes a lent entry's id, `lent_id(serial, slot, index)`, its bytes and, unless `size` is NULL (alloc's), its size into the caller's memory, nothing else; keeps `SHARED_OK` and states its frame. |
| `release` | Now also gives the driver's own bytes back to its caller, a whole block of the slot's class that no table holds any more, and NULL for a lent buffer: `take_held` puts them in the pool, `take_buf_held` lends them. |
| `take_buf_held` (split) | -ENOENT exactly when no slot holds `user`, -EBUSY exactly when the OS still has its bytes, -EINVAL exactly when they aren't plain (`plain`, KINDS' column), -ENOMEM only for the driver's own bytes with the lent table full; else what arrived (`arrived_of`, as take counts it), with the slot free and the id naming a LENT entry (`lends`) whose bytes are `*ptr` and size `*size`. A lent buffer keeps its id; the driver's own bytes are lent under the next serial, `*ptr` their old address and `*size` the op's length. Keeps `SHARED_OK`, the table's entry for the driver and every held slot that still holds. |
| `ratio_driver_take_buf_msg` | The same through a live handle, -EBADF for a dead one, -EINVAL (after -EBADF) for a NULL `id`, `ptr` or `size`. The ENOENT, EBUSY, EINVAL and ENOMEM clauses hold of the state before the call; the same-id clause is left to `take_buf_held`, as the returns drained first may change lent entries under `take_returns`' trusted contract. |
| `ratio_driver_take_buf` | `take_buf_msg` with no message: -EBADF for a dead handle, -EINVAL for a NULL out-parameter, and the invariant. |
| `ratio_buf_alloc` (split) | -EBADF for a dead handle; -EINVAL, unless -EBADF, for a length over `RATIO_MAX_DATA` or a NULL `id` or `ptr`; else 0 or -ENOMEM. On 0 the id is new: it names a LENT entry (`lends`) under the next serial, whose bytes are `*ptr` and size `len`. Keeps `SHARED_OK` for a live handle. |

`lend` relies on the free list's head being UNLENT, which `SHARED_OK` now says (`free_head`). The rest of the list is
UNLENT too, but no invariant over the whole list proved: each form tried (a `next` chain with no repeats, back
pointers, a stack of positions) put a quantifier over the list into every goal, and Alt-Ergo then timed out on goals
of functions that never touch it, even at 60 s. So `lend` checks that the next entry is UNLENT before it makes it the
head, and ends the list there if not: a check that never fails, which the proof rests on.

The lent table grows in `lent_room`, trusted as `held_slot` is: `realloc` is outside WP. `ratio_buf_alloc` makes room
before it takes a block from the pool, so a failed growth costs no block.

`take_buf_held` frees the op's slot (`release`) before it lends the slot's own bytes (`lend`): between the two the block
is in no table, only in a local, so no step of take_buf puts one block in two places. The old code lent the bytes
first and cleared the slot after. That ordering matters because `SHARED_OK` couldn't catch a block in two places
([What is left](#what-is-left), 2).

### Row 9: the return stack

A lent buffer given back off its owner's thread goes on its slot's return stack (`ratio_buf_return`), a list of
malloc'd nodes other threads push on; the owner's next call takes the whole stack and frees each id as
`ratio_buf_free` would. The push is GenMC's (`returns.c`). The drain is WP's now:

| Function | Proved |
|---|---|
| `free_returns` | Takes the slot's stack, leaving `then` (NULL, or CLOSED at close), and frees each node's id with `free_lent` and the node with `free_node`. Every id given back is freed after, unless it names no lent buffer or the OS still has it: `!lends(d, id) \|\| busy(d, id)` for each node's id. Keeps `SHARED_OK`, the driver's tables in place, and every held slot that still holds. The loop ends: its variant is the stack's length. |
| `free_lent` | Also: only the freed entry changes, none on an error; an entry still lent after is as it was, and so is a HELD entry the OS still had, with its op's phase. So no id becomes lent, and a busy one stays busy. And the slot's stack is as it was. |
| `owned` | Also requires `returns_live(handle)`, below, which it passes on to the drain; so do the six owner calls proved over it. |

The stack is a list (`returns_ok`, in `common.c`): NULL, or `returned_len(head)` nodes, node i being
`returned_at(head, i)`, each one's `next` the next, the last's NULL. Each node is a whole malloc block, never CLOSED, and
apart from the handle table and from the driver's struct and tables. The two functions are named, not defined (an
`axiomatic` with no axioms): the list's nodes are what `returns_ok` says of them. A list given as indexes needs no
induction: a frame over the driver's writes keeps each node by itself, where an inductive list predicate would need one
per write, which Alt-Ergo can't do. The loop counts nodes in a ghost `i`, so `returned_len` is at most `SIZE_MAX`;
each node is a block of 16 bytes, so there are fewer. The drain reads each node against the memory at its start: the
loop writes only the driver's tables, apart from every node, so no invariant over the rest of the list is needed.

Other threads build the stack, outside WP's sequential world, so the proof takes it as given at each owner call:
`returns_live(handle)` (a live handle's stack is `returns_ok`) is a new `requires` of `owned` and of each proved
function that calls it (`ratio_driver_take`, `take_msg`, `take_buf`, `take_buf_msg`, `ratio_buf_alloc`,
`ratio_buf_free`), beside `table_ok`. GenMC checks that the pushes build such a list.

CLOSED was `(struct returned *)&table`, a cast ACSL refuses; it is a node of its own now, `closed_stack`, which no
give-back's malloc can be. The same comparisons, the same results.

What is still trusted is `take_returns`' `ensures table_ok`. `take_returns` is the fast path (nothing given back,
nothing to do) and a call of `free_returns`, which writes the slot's stack and the driver's tables alone; that keeps
every other driver's `slot_ok` and every pair `apart` is a frame, which WP states and Alt-Ergo couldn't follow in time.
Tried: the frame of the other drivers as ensures of `free_returns` (`\forall struct shared *e; \old(apart(d, e) &&
away(e)) ==> ...`): a single field of their entries proves in about 15 s, a whole entry (13 fields through the loop's
and `free_lent`'s havocs) not in 300 s, nor in 60 s with each table's base address apart from the other driver's; and every asserted
step in `take_returns` itself, whose goals carry `table_ok`, timed out at 90 s. No other proved function keeps
`table_ok` across a write to a driver's tables: the others ensure their own driver's `SHARED_OK`.

### Row 10: close

Close drains the return stack, leaves it CLOSED, and frees what no one else may use: the spare buffers, the bytes of
ops the OS let go of (FREED) and the two tables. It leaks the rest on purpose (CONTRACT.md §11): bytes the OS may
still write, and LENT buffers, whose pointers a binding may keep.

| Function | Proved |
|---|---|
| `ratio_driver_close` | -EBADF for a handle that isn't live, else 0 (or -EBADF from `owned`, for another thread's). On 0 the handle was live and is dead now: the slot is free and sound (`slot_ok`), its owner 0, its stack CLOSED, so every later give-back gets -EBADF, and `lent_serials` carries the driver's last serial to the slot's next driver, so the closed driver's ids miss its buffers. |
| `shut` | Close's work under the lock: the serial is kept, `drain_closed`, the driver's fds leave the bitmap, `destroy` frees, and the slot lets go of the driver (NULL). Owner 0, stack CLOSED, generation as it was. |
| `drain_closed` (split) | The owner first, 0, then `free_returns(d, CLOSED)`: the driver keeps `SHARED_OK`, its tables in place, the stack CLOSED, the owner 0 and the generation as it was. |
| `destroy` | Each pointer it frees is a whole block of a pool class (`free_block`'s `block(p, k)`): a spare (`spare_ok`), or the bytes of a held slot whose op is FREED, never IN_OS or NOTIFYING: the slot's own block (`held_ok`), or, for a lent buffer, the block of its entry, which is then HELD, not LENT (`lent_linked`). The held and lent tables are freed at offset 0. It writes nothing. |

`slot_ok` says two more things of a live driver, for close: its fds are below `DRIVER_FDS`, as open checks, so
clearing their bits stays in the bitmap; and its held and lent tables are at offset 0 of their blocks, `realloc`'s
in `held_slot` and `lent_room` (trusted). Nothing proved writes either: no function assigns a driver's fds, and only
those two trusted ones its tables' addresses.

What row 10 doesn't prove is that each block is freed once. `SHARED_OK` doesn't rule out one block on a spare stack
and in a held slot, or in two held slots ([What is left](#what-is-left), 2), so `destroy` could free one twice as
far as the proof knows. By reading the code no step puts a block in two places (item 2 says why).

`ratio_driver_open` is not proved. Until stage 5 it called `destroy` on a new driver whose fds were out of range, or
when no slot was free, while `lent_free` was still 0, so `shape` didn't hold (`destroy` doesn't read it, so nothing
went wrong). Eva found it ([stage 5](#stage-5-eva)); open now sets `lent_free` first.

Close's drain is checked in two halves. `owned` drains the stack and, by `take_returns`' trusted contract, leaves it
NULL; `drain_closed` then drains it to CLOSED under the proof's sequential model, where it is empty. What other
threads push in between, while close sets the owner to 0 and before the stack is CLOSED, is GenMC's: `returns.c`
races two give-back threads against the owner's call and close.

## Stage 4: socket.c's bounds

**50 functions, 3043 goals, Alt-Ergo only**: stage 3's 2606 and `socket.c`'s 437, in the Bytes model. Every goal
proves at the pinned 60 s, the slowest in 22.9 s (one of `common.c`'s Typed goals, with an Eva run beside it);
`socket.c`'s slowest takes 1.8 s. None proves `\false`
at its entry.

`socket.c` moves addresses and datagram metadata between the portable structs (`struct ratio_addr`,
`struct ratio_dgram`) and the OS's sockaddrs and control messages: at push for SENDTO, CONNECT and SENDMSG
(`check_addr`), at take for RECVFROM and RECVMSG (`write_msg`). Stage 4 proves those moves stay in their buffers, with
`-wp-rte` as everywhere, in the Bytes model as `check_addr` and `fill` are.

| Function | Proved |
|---|---|
| `to_sockaddr` | The contract `common.h` already gave it, trusted until now: -EAFNOSUPPORT exactly for a family that is none of INET, INET6, UNIX, -EINVAL exactly for a Unix path over `UNIX_PATH`, and on 0 a sockaddr of 1 ..= 128 bytes in the caller's 128. Each copy stays in its struct: a Unix path's at most 108 bytes into `sun_path`. |
| `from_sockaddr` | Reads only the first `len` of the 128 bytes it is given, and none if `len` is out of 2 ..= 128; writes only the `ratio_addr`, whose family is a RATIO_AF_* and whose path is at most `UNIX_PATH` bytes (an ensures new in stage 4). |
| `add_control` | One control message at `control + *used`: its header and `n` bytes of data within `CONTROL`, and `*used` moved by exactly `CMSG_SPACE(n)`, so the next starts aligned. |
| `to_control` | The contract `common.h` gave it, trusted until now: 0, -EOPNOTSUPP or -EINVAL, and on 0 at most 240 bytes. The most it writes is 112: GSO, TOS and traffic class 24 each, IPv6 packet info 40. |
| `from_control` | The walk over a RECVMSG's control messages reads only the first `min(len, 240)` bytes: each header lies wholly in them (`__cmsg_nxthdr`), and each message's data is cut at their end. The walk ends: each step moves forward. |
| `__cmsg_nxthdr` | glibc's step from one control message to the next, copied: the next header lies wholly in the buffer, past this one, or there is none. |

The proof is of the Linux build with glibc on x86-64: `socket.c`'s `__linux__` branches. The BSDs' and `_WIN32`'s
are not checked, nor `socket.c`'s blocking helpers (`ratio_listen` and the rest), which only pass the proved
functions' results to the OS.

**Proof headers.** Frama-C's own libc can't parse `socket.c`, and where it can, it lays out what matters otherwise
than glibc: it has no `netinet/udp.h`, no `struct in_pktinfo` and no CPU affinity in `sched.h`; its `in6_pktinfo`'s
index is signed; and its `struct cmsghdr` is 12 bytes, a 4-byte length with the data at +12, where glibc's is 16, a
`size_t` length with the data at +16. A bound proved over the first would not hold for the second. So
`sys/proof/include` holds headers for Frama-C only, which `sys/Makefile` puts ahead of Frama-C's libc (`CPP`): each
includes Frama-C's own and adds or replaces only those names, copied from glibc 2.43: the control message's layout,
`CMSG_FIRSTHDR` and `__cmsg_nxthdr`'s body, the two packet-info structs, and the affinity names. `CMSG_ALIGN`,
`CMSG_SPACE` and `CMSG_LEN` are Frama-C's, the same as glibc's.

**A fix.** `from_control` read each message's data by the message's own length, so a last header near the end of the
buffer with a large length would have made it read past the 240 bytes. The kernel never writes one: it cuts a
message that doesn't fit and says so in its length. But the contract promised to read only those bytes, so each
message's data is now cut at the end of the filled bytes (`uncontrol_clamp` below fails without it).

**Trusted.** Two facts of arithmetic, as axioms beside `__cmsg_nxthdr`: `x & 7 == x % 8`, and glibc's two roundings
agree, `CMSG_ALIGN(x) == x + __CMSG_PADDING(x)`, each for `x` below 2^32. WP has no law linking `&` to `%`, so
Alt-Ergo can't prove either, alone or with WP's bitwise tactics, and the image has no other sound prover.
`sys/proof/cmsg_align.c` checks both for every such `x` with the libc it is compiled with, and `make prove` runs it
first. They are used only in `__cmsg_nxthdr`; the vacuity probes, which would prove `\false` from contradictory
axioms, fail there as everywhere.

**Contracts.** `to_sockaddr`'s two "exactly" clauses now read `ratio`'s fields at entry (`\old`). As written they read
them after the call, and nothing said `ratio` and `addr` are apart, so as far as the proof knew the call's own writes
could change the family they named. Every caller passes memory apart (`check_addr`'s peer and head), where the two
readings agree. `add_control` and `__cmsg_nxthdr` are new contracts; `add_control` requires `n > 0` (each call passes a
`sizeof`; memcpy's contract has an empty case Alt-Ergo couldn't use) and `__cmsg_nxthdr` a buffer below 4 GiB
(`from_control`'s is at most 240 bytes).

## Stage 5: Eva

`make eva` runs Frama-C's Eva over the driver's files that need no kernel ring, `common.c`, `socket.c`, `posix.c` and
`version.c`, as one closed program, `sys/proof/eva.c`. Its backend is a model of the OS: room for every op or
-EBUSY, and at reap any op the OS has completes with any result, an output's bytes, sender and control messages all
unknown within their room, as a backend writes them. Its `main` opens a driver, and one whose fds are past the
bitmap, which open destroys; then calls every entry point in any order, any number of times, with any arguments:
handles live, stale and forged, any user, op, length and lease id, and bytes Eva knows nothing of. Last come
`socket.c`'s blocking helpers and `posix.c`'s file ops on any bytes, the OS answering as Frama-C's libc specs allow.
Eva reaches all 98 functions `main` can call, and 1946 of their 1998 statements (`eva.log` lists the rest by
function), in about 3 minutes at its default precision. Eva's alarms are every place it can't rule out undefined
behaviour: an access out of bounds, a read of an uninitialized or freed value, an overflow, a misaligned pointer.

**625 alarms, none certain.** Eva marks an alarm invalid when the fault happens on every path that reaches it; none
is. The first run had two such statuses, and each was looked at:

- **A fault, fixed.** `ratio_driver_open` called `destroy`, whose requires is the driver invariant, on a new driver
  whose `lent_free` was still 0, not `LENT_NONE`. Harmless, as both its tables were empty, but a
  call outside its contract. Open now sets `lent_free` first.
- **The harness.** `check_addr`'s copy of the address was invalid where `main` passed NULL or a buffer as one value:
  `check_len` refuses NULL before it, which Eva couldn't see in the joined value. Each now has a call site of its own.

What Eva can't follow is the driver's heap. The held and lent tables grow by `realloc` and the pool's blocks come from
`malloc`; Eva keeps one summary per allocation site, so once a table has been grown or freed more than once it no
longer knows which of its bytes are written, or whether a pointer into it is to the live table or a freed one. Most
alarms are about that summary, not the code. More precision doesn't help: at `-eva-precision 3` the run hadn't ended
after 30 minutes, and four rounds of calls unrolled, with 32 precise allocations a site, still left 622 of 625.

| Where | Alarms | Why none is a fault |
|---|---|---|
| The functions WP proves | the rest | WP proves these same accesses, with `-wp-rte`, for any state the function's requires allow. Eva can't carry those requires (`SHARED_OK`, a quantified invariant) through its summary of the heap. |
| `ratio_driver_drain` (35), `ratio_buf_return` (20), `take_returns` (12), `lent_room` (3), `held_slot` (2) | 72 | The heap summary: a held slot, lent entry, driver field or handle slot read as uninitialized, out of bounds or freed. `held_slot` zeroes the slots it grows and `lent_room` links the entries it grows, so each slot below `held_cap` and entry below `lent_cap` is written; a driver's tables are freed only by `destroy`, after which no handle names it. `ratio_buf_return`'s slot is `id / 2^20 % 1024`, always in the table. |
| `proof/eva.c`: the model's reap (54), `main` (5) | 59 | The same summary, in the harness: the reap reads the held table as `drain` does, and `main` keeps the last lease id and pointer, written through that heap. |
| `listen_on` (3), `ratio_bind_datagram` (3), `ratio_connect_datagram` (1) | 7 | A relation Eva doesn't keep: the address and its length are written when `addr_in` gives 0, and read only then. |
| `ratio_set_option` (1), `file_op` (1), `ratio_pin_thread` (1) | 3 | The libc specs: Frama-C's `getsockname` and `fstat`, and the proof header's `sched_getaffinity`, don't say they fill the struct they are given on success. |
| `error_of` (1), `ratio_local_port` (1) | 2 | `errno` is any `int` in Frama-C's libc, where POSIX's are positive: `-e` could overflow at INT_MIN, and a failed `ratio_local_addr` give 0 or more, so its address looks read unwritten. |

That is 143 alarm sites outside the proved functions, each with its reason; every other alarm is in proved
functions. `make eva` fails when the count changes, so each new alarm is looked at before it is let in.

**Not covered.** `uring.c` talks to the kernel through rings the kernel writes into shared memory (`mmap` of
`io_uring_setup`'s fd), and `epoll.c` through `epoll`, `eventfd` and `timerfd`, none of which Frama-C's libc has; Eva
would need a model of each first, so neither is in the run. Their hooks into `common.c` are the trusted backend
contracts, the ring's atomics are GenMC's (`ring.c`, `wake.c`), and both run under the tests and the fuzzer with
ASan and UBSan. `kqueue.c` and `iocp.c` are other OSes', as are `socket.c`'s and `posix.c`'s branches for them.

## How the proofs were checked

A proof can pass for the wrong reason. Each claim above passed three checks:

1. **Vacuity.** `make prove-vacuity` puts `assert \false` first in each proved function and runs WP on it. All 50
   must fail, and do (0 of 50 proved). A proved probe would mean that function's requires are contradictory under
   WP's memory model, and its proofs empty. One was: kept as a plain value, as WP keeps a global whose address C
   never takes, the handle table made every live driver contradictory, and `owned` without its generation check
   still "proved". `-wp-alias-vars=table` fixed it (ISSUES.md, "Proof tool issues", 2).
2. **Mutants.** Each row below is one change to `common.c`, proved with the same flags. Every one must fail some
   goal; a mutant that still proves is a hole in the contract.
3. **Behaviour.** No refactor below changes what the driver does: `make -C sys test`, the fuzzer (150 s each on
   io_uring and on epoll, ASan and UBSan) and `bazel test //:driver_test //:ratio_test` pass.

115 mutants, the rows of `sys/proof/mutants.tsv`, run by `make mutants` (stages 0 and 1's 52, stage 2's 10, stage 3's 39,
stage 4's 14). All are
killed; one is equivalent, explained below. "Fails" names the goals Alt-Ergo couldn't prove; an `assert` there is a hint that restates the
clause at the point it must hold, so its failing is the clause's.

| Mutant | Function | Change | Fails |
|---|---|---|---|
| `lent_serial` | `lent_of` | drop the serial check | ensures (11/12) |
| `lent_slot` | `lent_of` | drop the driver-slot check | ensures (11/12) |
| `lent_phase` | `lent_of` | accept an UNLENT entry | ensures (11/12) |
| `lent_bound` | `lent_of` | `index > cap` for `index >= cap` | two memory accesses, ensures (11/14) |
| `owned_generation` | `owned` | drop the generation check | the generation assert (30/32) |
| `owned_owner` | `owned` | accept any nonzero owner | the owner assert (28/29) |
| `owned_slot` | `owned` | drop the slot bound | an index bound (31/33) |
| `notify_generation` | `ratio_driver_notify` | drop the generation check | ensures (18/19) |
| `notify_slot` | `ratio_driver_notify` | drop the slot bound | an index bound, an assert (19/21) |
| `held_user` | `held_of` | drop the full-user compare | ensures (9/10) |
| `held_bound` | `held_of` | `index <= cap` | two memory accesses, ensures (10/13) |
| `held_free` | `held_of` | accept a free slot (NULL bytes) | ensures (9/10) |
| `release_phase` | `release` | a lent buffer back to UNLENT, not LENT | ensures, an assert (48/50) |
| `reaped_phase` | `reaped` | mark the op IN_OS, not FREED | ensures (34/35) |
| `reaped_result` | `reaped` | record `result + 1` | ensures, a signed overflow (34/36) |
| `arrived_cap` | `arrived` | don't cap at the buffer's length | ensures (8/10) |
| `arrived_output` | `arrived` | count an input op's result | ensures (11/12) |
| `class_off_by_one` | `class_of` | one class higher | ensures (13/14) |
| `take_len` | `ratio_driver_take` | pass `out_len + 1` | requires, assigns, ensures (8/11) |
| `opcode_own_fd` | `check_opcode` | drop the own-fd check | ensures (17/20) |
| `opcode_bound` | `check_opcode` | `opcode > N` for `opcode >= N` | an index bound (24/25) |
| `opcode_close` | `check_opcode` | let a CLOSE of a driver's fd through | ensures (22/23) |
| `user_notify` | `check_user` | accept `NOTIFY_USER` | ensures (9/10) |
| `user_tagged` | `check_user` | accept a tagged user | ensures (9/10) |
| `user_zero` | `check_user` | accept user 0 with data | ensures (9/10) |
| `user_bound` | `check_user` | `> RATIO_MAX_HELD` for `>=` | ensures (10/11) |
| `len_lent` | `check_len` | let a lent buffer carry any kind | ensures (27/28) |
| `len_tail` | `check_len` | hold the tail as payload | ensures (27/29) |
| `len_head` | `check_len` | leave the head out of the limit | ensures (27/29) |
| `len_exact` | `check_len` | drop the exact length | ensures (27/28) |
| `len_null` | `check_len` | refuse NULL input only when empty | ensures (28/29) |
| `path_last` | `check_path` | accept a path with no NUL | ensures (15/16) |
| `path_max` | `check_path` | allow 4097 bytes | ensures (15/16) |
| `flags_known` | `check_flags` | accept unknown flags | ensures (8/9) |
| `flags_width` | `check_flags` | the known-flag mask 32 bits wide | ensures (9/10): flags above bit 31 would pass |
| `flags_makes` | `check_flags` | CREATE, TRUNCATE or EXCL without a write | ensures (7/8) |
| `addr_msg` | `check_addr` | don't convert SENDTO's address | ensures (49/51) |
| `addr_meta_none` | `check_addr` | treat every SENDMSG as to the connected peer | ensures (55/57) |
| `addr_control` | `check_addr` | convert the metadata even after a bad address | ensures (55/58) |
| `fill_payload` | `fill` | copy one byte past the payload | memmove's requires, assigns (33/36) |
| `fill_control` | `fill` | copy 16 bytes past the control messages | memcpy's requires (34/36) |
| `push_reserved` | `push` | drop the reserved-user check | ensures (32/33) |
| `push_slot` | `push` | drop the slot check of a user with data | `enqueue`'s requires (31/32) |
| `push_path` | `push` | drop OPENAT's path check | ensures (31/33) |
| `push_flags` | `push` | drop OPENAT's flag check | ensures (31/33) |
| `enqueue_exists` | `enqueue` | drop -EEXIST | `hold`'s requires (937/941) |
| `enqueue_busy` | `enqueue` | drop -EBUSY for a HELD lent buffer | `hold`'s requires (940/941) |
| `enqueue_size` | `enqueue` | drop the lent buffer's size check | an assert (940/941) |
| `hold_phase` | `hold` | leave the lent buffer LENT | an assert (33/34) |
| `hold_user` | `hold` | record user 0 on the lent buffer | an assert (33/34) |
| `class_small` | `class_of` | `len < 32` for `len <= 32` | rejected (12/14), but **equivalent**: at 32 the clz path gives class 0 too. WP rejects it only because the clz contract's second special case starts at 64. |
| `release_class` | `take_held` | give a buffer back as `class_of(len)`, without its head, not its recorded class | `unpool`'s requires (57/58) |
| `pooled_class` | `pooled` | pop class k - 1's stack | ensures (28/29) |
| `pooled_size` | `pooled` | `malloc` half the class's size | ensures (26/27) |
| `unpool_full` | `unpool` | drop the stack's `SPARES` check | an index bound, asserts, assigns, ensures (26/30) |
| `unpool_class` | `unpool` | push onto class k - 1's stack | asserts, assigns (31/34) |
| `enqueue_class` | `enqueue` | the class of the payload alone, without the head | an assert, `hold`'s requires restated (941/942) |
| `take_arrived` | `take_held` | copy up to the held length, not what arrived | assigns, ensures (50/53) |
| `take_head` | `take_held` | copy from the head, not the payload | the copy's assert (53/54) |
| `take_release` | `take_held` | keep the slot after the take | ensures (44/45) |
| `take_busy` | `take_held` | take an op the OS still has | assigns, ensures (49/53) |
| `write_msg_room` | `write_msg` | write the report whatever `msg_len` | assigns, `memcpy`'s requires (29/31) |
| `free_busy` | `free_lent` | free a buffer the OS still has | the EBUSY ensures, a frame assert (196/197) |
| `free_stale` | `free_lent` | free an id that names no lent buffer | a null access, asserts (378/380) |
| `free_release` | `free_lent` | leave the reaped op's slot holding | the held-slot frame after `unlend` (222/223) |
| `unlend_phase` | `unlend` | leave the entry LENT | ensures, an assert (22/25) |
| `unlend_head` | `unlend` | leave the entry off the free list | ensures (22/23) |
| `buf_free_id` | `ratio_buf_free` | free the next id | the ENOENT, EBUSY and freed ensures (18/21) |
| `lend_check` | `lend` | take the next free entry without checking it is UNLENT | ensures (36/37) |
| `lend_serial` | `lend` | keep the old serial | an assert, ensures (37/40) |
| `lend_phase` | `lend` | leave the entry UNLENT | ensures (41/43) |
| `lend_out_serial` | `lend_out` | write the id of the next serial | an assert (28/29) |
| `lend_out_ptr` | `lend_out` | write the free list head's bytes | a memory access, ensures (28/30) |
| `buf_alloc_room` | `ratio_buf_alloc` | skip the lent table's growth | an assert (57/58) |
| `buf_alloc_len` | `ratio_buf_alloc` | drop the length check | `class_of`'s requires, the EINVAL ensures (59/61) |
| `release_frame` | `release` | also clear slot 0 | an assert, assigns (51/53) |
| `release_own` | `release` | give a lent buffer's bytes back as the driver's own | ensures (46/47) |
| `lend_out_size` | `lend_out` | write a size one too large | ensures (28/29) |
| `take_buf_busy` | `take_buf_held` | take_buf an op the OS still has | the EBUSY and EINVAL ensures (153/158) |
| `take_buf_plain` | `take_buf_held` | lend any kind of bytes | an assert (`msg` 0), the EINVAL ensures (152/156) |
| `take_buf_room` | `take_buf_held` | skip the lent table's growth | an assert, `lend`'s requires restated (99/100) |
| `take_buf_release` | `take_buf_held` | lend the slot's bytes and keep the slot | asserts (255/257) |
| `take_buf_index` | `take_buf_held` | give a lent buffer's next entry | an assert, the same-id ensures (169/171) |
| `take_buf_arrived` | `take_buf_held` | count the held length, not what arrived | the count's assert (169/171) |
| `take_buf_len` | `take_buf_held` | lend the driver's bytes at half their length | the size ensures (170/171) |
| `take_buf_msg_null` | `ratio_driver_take_buf_msg` | drop the NULL `size` check | `take_buf_held`'s requires (17/19) |
| `returns_skip` | `free_returns` | skip every other node | the loop's place in the list, its end (59/61) |
| `returns_then` | `free_returns` | leave the stack NULL, whatever `then` | the stack's invariant (59/60) |
| `returns_closed` | `free_returns` | free CLOSED for the node | `free_node`'s requires (59/60) |
| `returns_id` | `free_returns` | free the id after the node's | the freed-id assert, a loop invariant (58/60) |
| `free_frame` | `free_lent` | also shrink entry 0's size while it is LENT | the lent table's frame after `unlend`, an assert (928/931) |
| `destroy_phase` | `destroy` | free a held slot's bytes whatever its phase | the reaped assert (51/52) |
| `destroy_null` | `destroy` | free a FREED slot's bytes without checking the slot holds | an assert, a memory access, `free_block`'s requires (49/52) |
| `destroy_spares` | `destroy` | free one spare past the stack | an index bound, an assert, the loop invariant (50/53) |
| `destroy_table` | `destroy` | free the lent table one entry in | `free_lents`' requires (52/53) |
| `destroy_entry` | `destroy` | free the next lent entry's bytes | a memory access, `free_block`'s requires (51/53) |
| `drain_owner` | `drain_closed` | leave the owner | ensures (16/17) |
| `drain_open` | `drain_closed` | drain the stack to NULL, not CLOSED | ensures (20/21) |
| `shut_driver` | `shut` | leave the slot's driver | ensures (16/17) |
| `shut_serial` | `shut` | drop the serial | ensures (14/15) |
| `close_owner` | `ratio_driver_close` | go on without a driver from `owned` | an assert, `shut`'s requires (16/19) |
| `sock_unix_len` | `to_sockaddr` | accept a Unix path one byte over `UNIX_PATH` | ensures, a memory read (121/123) |
| `sock_family` | `to_sockaddr` | accept family `NFAMILIES` | an index bound (122/123) |
| `sock_size` | `to_sockaddr` | 20 bytes more for a Unix path | memcpy's source and destination (121/123) |
| `unsock_len` | `from_sockaddr` | accept a sockaddr of 129 bytes | memcpy's source and destination (87/89) |
| `unsock_room` | `from_sockaddr` | drop the path's cap at `sun_path` | an index bound, ensures, assigns, memcpy (83/87) |
| `control_space` | `add_control` | move by `CMSG_LEN`, not `CMSG_SPACE` | ensures (17/18) |
| `control_data` | `add_control` | copy one byte of data more | memcpy, assigns, ensures (10/18) |
| `control_info6` | `to_control` | 200 bytes more of IPv6 packet info | `add_control`'s requires (74/76) |
| `uncontrol_clamp` | `from_control` | drop the cut at the filled bytes' end | a memory access, memcpy's source (106/110) |
| `uncontrol_len` | `from_control` | walk `len` bytes, past 240 | memory accesses, `__cmsg_nxthdr`'s requires (100/108) |
| `uncontrol_info6` | `from_control` | read IPv6 packet info from a shorter message | memcpy's source (111/112) |
| `uncontrol_number` | `from_control` | read an int from a message of 1 byte | memcpy's source (111/112) |
| `nxthdr_room` | `__cmsg_nxthdr` | check room for a header, not with its padding | the `fits` assert (18/19) |
| `nxthdr_len` | `__cmsg_nxthdr` | drop glibc's check of the length | the `fits` assert (15/16) |

A first `len_tail`, `data_len + 1 < tail` for `data_len < tail`, still proved: the tail check is redundant, as data
shorter than its tail wraps the payload's length past `RATIO_MAX_DATA`, which the next check refuses. The check stays,
as the reason a length is refused, and the row mutates the length itself.

`class_of` is proved to fit `len`, not to give the smallest class that does: a larger class wastes memory but is
safe, so the contract doesn't say more.

## What is assumed

Each assumption is written in the code next to what it covers.

| Assumption | Where | Why |
|---|---|---|
| Threads don't race: atomics are plain reads and writes | `sys/proof/proof.h` | WP has no concurrency model. The table lock, cross-thread notify, the returned-lease stack and IOCP's epochs are checked by TSan and `driver_test`, and model-checked with GenMC ([below](#concurrency-the-lock-free-code-under-genmc)). |
| `take_returns` keeps `table_ok`; and what its assigns leave (`SHARED_OK`, the slot's driver, generation and owner, the driver's tables in place, every held slot that still holds), and the stack it leaves, `then` (since row 10: close needs `owned`'s drain to leave NULL) | contract in `common.c` | Its work is `free_returns`', proved ([row 9](#row-9-the-return-stack)); what is trusted is that writing the slot's stack and one driver's tables keeps every other driver's invariant, a frame Alt-Ergo couldn't follow in time. Before stage 3 the whole drain was trusted: the exchange and the loop over the stack. |
| A live handle's return stack is a list of good nodes (`returns_live`) | `requires` of `owned` and its proved callers | Other threads push on it (`ratio_buf_return`), which WP's sequential model can't follow; GenMC checks the pushes (`returns.c`). |
| The atomic exchange is a read then a write | `sys/proof/proof.h` | As for the other atomics: threads are the model checker's. |
| `memcpy` copies `n` bytes of `uint8_t` | `copy_bytes` in `common.c`, under `__FRAMAC__` | libc's contract is over `char`, which the Typed model keeps apart from `uint8_t`. Only take's copy goes through it. |
| `malloc` gives NULL or a new block of the length asked, at offset 0 and none of the driver's struct or tables; `free` takes a whole block of a pool class (`free_block`), a held or lent table at offset 0 (`free_held`, `free_lents`), and a return stack's node that is not CLOSED (`free_node`) | `new_block`, `free_block`, `free_held`, `free_lents` and `free_node` in `common.c`, under `__FRAMAC__` | WP doesn't model allocation (`\fresh`, `\freeable`), so a freed block stays valid in the proof: what is proved of a free is what it is given, not what happens after. The pool's calls, `destroy`'s frees and the nodes' frees go through them. |
| `held_slot` keeps `SHARED_OK` and gives the slot of the user's low 32 bits, or NULL | contract in `common.c` | It grows the held table with `realloc`, which WP doesn't follow. |
| A live driver's held and lent tables start their blocks (`\offset` 0), and its fds are below `DRIVER_FDS` (`slot_ok`, row 10) | `requires table_ok` of each owner call | `realloc` in `held_slot` and `lent_room` gives a whole block, and open refuses a driver with larger fds; neither is in a proved contract. No proved function writes a driver's fds or its tables' addresses, and, as with the rest of `table_ok` ([row 9](#row-9-the-return-stack)), no owner call proves it again for the next. |
| `lent_room` keeps `SHARED_OK` and gives 0 exactly when the free list has an entry, else -ENOMEM; the cap only grows, the old entries stay as they were, and memory apart from the old table is apart from the new one | contract in `common.c` | It grows the lent table with `realloc`, which WP doesn't follow. The last clauses say the new table is new memory: a caller's pointers (`id`, `ptr`, `size`) and bytes (take_buf's `msg`, added in stage 3) stay apart from it. |
| `backend_room` changes nothing and gives 0, -EBUSY or -ENOMEM; `backend_queue` keeps `SHARED_OK`, writing only the op's `op` field and its held bytes | `common.c`, under `__FRAMAC__` | Each backend's own queue, which common.c doesn't model. |
| glibc 2.43's control-message layout, `CMSG_FIRSTHDR`, `__cmsg_nxthdr` and packet-info structs, and its CPU affinity names, x86-64 | `sys/proof/include`, copied | Frama-C's libc lacks them or lays them out otherwise ([stage 4](#stage-4-socketcs-bounds)). The proof of `socket.c` is of the Linux build with glibc. |
| `x & 7 == x % 8` and `CMSG_ALIGN(x) == x + __CMSG_PADDING(x)`, for `x` below 2^32 | axioms in `sys/proof/include/sys/socket.h` | WP has no law linking `&` to `%`. `sys/proof/cmsg_align.c` checks both for every such `x`, and `make prove` runs it. |
| `memcpy` copies bytes into a struct | Frama-C's libc | Which struct a run of bytes is lies outside both models: `push`'s address checks are proved over the copy. |
| The Bytes model is sound | `-wp-model Bytes` | Frama-C 33 calls it experimental. It proves only the functions that move structs in and out of bytes: `check_addr`, `fill`, `write_msg` and `socket.c`'s six; each is checked by mutants like the rest. |
| WP's memory-model hypotheses: a pointer argument points into none of `common.c`'s globals (the handle table, `OPCODES`, `KINDS`, the fd bitmap) or `socket.c`'s (`FAMILIES`, `CONTROLS`) | stated by WP for each function (`Memory model hypotheses` in the log) | Callers pass the caller's or the driver's heap memory. |
| `backend_notify` keeps the driver and gives at most 0 | `common.c` | A write to the backend's own fd or port. |
| `backend_close` writes nothing common.c reads | `common.c`, under `__FRAMAC__` | It closes the backend's fds and frees its records and the driver's struct, which common.c doesn't model. |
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
- **`push` is a table and checkers** (stage 1, above). `TAGGED` is a range of the low 32 bits instead of a bit and a
  mask, the same users; the OPENAT flag masks are 64 bits wide. `to_sockaddr` takes a typed `struct ratio_addr`, and
  `socket.c`'s three callers share `addr_in`, which copies the caller's bytes and replaced `family_of`. `fill` copies
  the payload with `memmove`, as nothing tells the proof the caller's data is no spare buffer. `enqueue` takes the op
  by value, so the proof knows the bytes it writes aren't the op. `check_len` negates its error as an `int64_t`:
  Frama-C gives an enum constant the enum's unsigned type, where C gives `int`.
- **take_msg's work is `take_held`**, and `owned` reads the slot's driver once into `d` (stage 2). Take copies with
  `copy_bytes`, `memcpy` outside Frama-C.
- **The pool is a stack per class in the driver**, not a list through the buffers' first bytes, and held slots and
  lent entries record their bytes' class (stage 2). One policy change: besides `SPARE_BYTES` (4 MiB) in all, at most
  `SPARES` (256) buffers of a class are kept. Classes of 16 KiB and up hit `SPARE_BYTES` first, as before; below that, a
  burst of more than 256 freed buffers of one class sends the rest back to `malloc`. CONTRACT.md says nothing of the
  pool, and no result changes. `release` frees its slot before it gives the bytes back, and `hold` marks the lent
  buffer HELD before it writes the slot: the same writes in another order.
- **`free_lent` takes the entry's index from the id** (`ID_INDEX`), the same value as the pointer difference it
  used, and puts the entry back on the free list through `unlend` (stage 3), a helper of one caller kept so the
  prover sees the invariant's frame on its own.
- **`lend` checks that the free list's next entry is UNLENT** before making it the head (stage 3, above). It always
  is; the check is there for the proof, which couldn't keep an invariant over the whole list.
- **`ratio_buf_alloc` is split**: `lent_room` grows the lent table (its `realloc`, trusted), `lend` takes the free
  entry, and `lend_out` writes the id and pointer out, each apart so its goals stay small. `ratio_buf_alloc` makes room
  before it takes a block from the pool, where it took the block first: on -ENOMEM from the growth no block is taken
  and given back. `take_buf` uses `lent_room` and `lend` too.
- **`ID_SERIAL` and `LENT_ID` nest their divisions and products** (`id / RATIO_MAX_HELD / DRIVERS`), the same values:
  three small lemmas over the nested form prove where one over the product timed out.
- **`release` states the lent-link bound first**, before its writes, where the prover finds it in a smaller context,
  and its contract says that every other held slot in use is as it was: `assigns` implied it, but `free_lent`'s
  prover took 20 s to derive it there.
- **take_buf_msg's work is `take_buf_held`** (stage 3), as take_msg's is `take_held`. It frees the op's slot with
  `release` before it lends the bytes, where it lent them first and cleared the slot after, with
  `*held = (struct held){0}`: NULL bytes already mean a free slot, and `hold` writes the whole slot when it is reused.
  The same writes, in another order, and the same results.
- **`release` gives the driver's own bytes back** instead of putting them in the pool: `take_held` calls `unpool`
  on them, `take_buf_held` lends them. `free_lent` only releases lent buffers, so it gets NULL.
- **`lend_out` writes the size too**, to `*size` unless it is NULL (`ratio_buf_alloc`'s caller passed the length
  itself). A store into the caller's memory proves only in a small context; written in `take_buf_held`, it timed out.
- **`SHARED_OK` is a macro of four conjuncts**, and `held_ok` and `lent_ok` are macros over each entry's value: the
  prover then has each part as a hypothesis of its own, and matches a write against the very term the invariant reads.

- **CLOSED is a node of its own** (`closed_stack`), not `(struct returned *)&table`, a cast ACSL refuses (row 9).
- **take_returns' drain is `free_returns`** (row 9), which takes the stack too, so its goals leave the handle table out.
  Nodes are freed through `free_node`, `free` outside Frama-C, in `ratio_buf_return` too.
- **`release` and `unpool` state frames of the lent table** their assigns already gave: `free_lent`'s prover finds
  them as ensures, not through each call's havoc.
- **Close drains with `free_returns(d, CLOSED)`** (row 10), where it called `take_returns(d, CLOSED)`: with a
  non-NULL `then`, `take_returns` always called `free_returns`, so the same code runs, without `table_ok` in the
  call's requires. Close's work under the lock is `shut`, and its first steps `drain_closed`, helpers of one caller
  apart for the proof, as `take_held` is: without the handle table's invariant in their goals, and each with few
  writes before its goals, they fit the prover.
- **Close's steps, reordered under the lock.** It was: owner 0, driver NULL, the fds' bits cleared, the drain, the
  serial kept, destroy. It is: the serial kept, owner 0, the drain, the fds' bits cleared, destroy, driver NULL. The
  owner is still the slot's first field written, so a give-back that reads it after gets -EBADF, and one that read it
  before meets CLOSED, as before. The rest is read only under `table_lock`, which close holds throughout (`notify`,
  open, and close itself), or not at all by other threads (`lent_serials`, the bitmap), so no thread sees the order.
  The proof needs it: a table store before a call left the driver's invariant, or the stored field, to a frame that
  timed out at 60 s; after the reorder each is a store with no call after it, or one store before the drain, in
  `drain_closed`. GenMC's `returns.c` (close racing two give-back threads) passes on the new order.
- **A free of a reaped lent buffer names the entry's bytes** (`destroy`): `d->lent[h->lent - 1].bytes`, where it
  named the slot's `h->bytes`. The same pointer: `hold` requires the slot's bytes to be the entry's, and neither
  changes while the entry is HELD. Tried as invariants instead, that equality in `lent_linked` and the tables' offsets
  in `shape` put goals of `free_returns`, `unpool` and `take_held` past 60 s in the full run; the offsets are in
  `slot_ok` now, which only owner calls' requires read.
- **`free_lent` states that the held and lent tables' sizes stay**, and `free_returns` asserts, before the busy ids
  stay busy, that each such id's entry and op phase are as they were. At stage 3's end `free_returns`' assert that no
  id became lent was flaky: the same code timed out at 60 s in one run of three, in about 20 s otherwise, as
  Alt-Ergo's times vary between runs of one goal. With both, the drain's slowest goal is 12 s in each of three runs.
- **`destroy` frees the spare stacks by index, from the bottom**, where it popped each (`--d->spares[k]`): the same
  blocks freed, in another order, and nothing written to the driver it is about to free, so its contract writes
  nothing. Its frees go through `free_block`, `free_held` and `free_lents`, `free` outside Frama-C.
- **The backends' hooks' contracts sit before `destroy`**, with the libc shims, so `destroy` sees `backend_close`'s.

## What is left

In the order it will be done:

1. **Row 9's last trusted part**, `take_returns`' `table_ok`: a frame over every other driver that may fit once the
   invariant gives each driver's blocks distinct base addresses, or with the ghost owners of item 2. Tried again in
   row 10: proving every clause of `take_returns` but `table_ok` (`-wp-prop=-`) still times out at 60 s on three
   goals, as `table_ok` is a hypothesis of each; and close keeping `table_ok` across its own two stores into the table
   timed out the same way, so close, like the other owner calls, ensures its own slot's `slot_ok`, not `table_ok`.
2. **One owner per block.** `SHARED_OK` says each held slot's, lent entry's and spare's bytes are the driver's to
   write and apart from its struct and tables (`buf_in`). It doesn't say they are apart from *each other*: nothing in
   the invariant rules out one block in two held slots, in a held slot and a LENT entry, in two lent entries, or on
   a spare stack and in a table. So the proofs show that each function keeps every block valid and every link
   between slots and entries, but not that no block has two owners. That is a gap in every function's proof, not
   take_buf's alone: `unpool` could push a block a lent entry still has, and its contract wouldn't object. By
   reading the code: `pooled` gives a block that is in no table (a new one or a spare it pops), `release` and
   `unlend` take one out of its table before `unpool` or `lend` puts it elsewhere, and `take_buf_held` frees the slot
   before it lends its bytes (above), so no step puts a block in two places. Stating that as an invariant takes a
   pairwise `\separated` over the held table, the lent table and the spare stacks, a quantifier over two indexes in
   every goal; the whole-list invariants of stage 3 (`lend`, above), which quantify over one index, already made
   goals of functions that never touch the list time out at 60 s. So it is not tried. A route that might fit is a
   ghost owner per block, written by the few functions that move one, so each goal reads one owner, not every pair.

Not planned for WP: `uring.c`, `epoll.c`, `kqueue.c` and `iocp.c` talk to the kernel through structs that would need
modelling first, and the concurrent parts are a model checker's (GenMC, [below](#concurrency-the-lock-free-code-under-genmc)), not WP's.

## Concurrency: the lock-free code under GenMC

WP proves sequential code; the driver also has code that other threads, or the kernel, run at the same time. [GenMC](https://github.com/MPI-SWS/genmc) checks that part: a stateless model checker for C11 that runs a small program in every execution its memory model allows, and reports failed asserts, races on plain memory, use after free and double free. It checks small bounded harnesses, not the unbounded driver, so what it shows is: no bug in any interleaving at these bounds.

`make -C sys genmc` (`GENMC=` the binary) runs every harness, then every mutant, and fails if a harness finds an error or a mutant survives. About two minutes on one core.

### Setup

- GenMC **v0.20.0** (commit fab5bba), the latest release, built from source with LLVM 20.1.8 (`cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/usr/lib64/llvm20/lib64/cmake`).
- Memory model **RC11** (`--rc11`, GenMC's default), which is C11's with no out-of-thin-air values.
- Flags pinned in `sys/proof/genmc/check.sh`: `--disable-estimation --disable-function-inliner -- -std=c11 -DRATIO_TEST_HOOKS -include cas.h`. GenMC's inliner never finishes on `uring.c` with `common.c`, so it is off for every harness.
- `cas.h` makes the driver's weak CASes strong. GenMC explores a weak CAS's spurious failures, so a loop around one has endless executions. Making them strong is sound for these loops: each one retries with the value its CAS read, so a spurious failure only means a slower thread, an interleaving GenMC already explores.

### What is checked

The harnesses are in `sys/proof/genmc/`. Four of them `#include` the real `common.c` (and `uring.c`), so GenMC checks the code that ships, not a copy. `harness.h` swaps in an allocator: blocks of 64 bytes or less come from a pool that hands back the last freed block first, so a freed address is reused at once and an ABA would show, and freeing a block that isn't live fails. Larger blocks use GenMC's own malloc, where GenMC catches use after free.

| Harness | Code | Threads and bounds | Checked in every execution | Executions |
|---|---|---|---|---|
| `returns.c` (2.4 lease return stack) | real `common.c`: `ratio_buf_return`, `take_returns`, `owned`, close | owner: two lent buffers, one owner call (drains the stack), close. Two threads give back three ids: buffer 0, buffer 1, then buffer 0 again (a double give-back racing the first) | each give-back gives 0 or -EBADF; a buffer is freed exactly when one of its give-backs gave 0, and never twice; one whose give-backs all gave -EBADF stays allocated (a LENT buffer at close); every stack node is freed (no lost id); `ratio_test_dropped_returns` counts exactly the extra give-backs; no races. Node addresses are reused straight away, so an ABA on the head is possible in the model | 20,100, 43 s |
| `notify.c` (notify from another thread) | real `common.c`: `ratio_driver_notify`, open, close, `owned` | owner: open, look for the wake, close, open again (same slot, next generation). Notifier: write a message, notify the first handle twice | an owner that sees the wake sees the message written before the notify; notify never touches a closed driver (no use after free); a notify on the closed handle gives -EBADF and never wakes the driver that took its slot | 10 |
| `ring.c` (io_uring ring indices) | real `uring.c` + `common.c`: `free_sqes`, `next_sqe`, `submit`, `reap`, open, wait, close | owner: three NOPs with waits and reaps over two SQEs and one CQE, so both rings wrap while ops are in flight. A kernel thread consumes SQEs (acquire `sq_tail`, release `sq_head`) and posts CQEs (acquire `cq_head`, release `cq_tail`) | no race on any SQE or CQE byte: the driver never fills an SQE the kernel may still read, and never reads a CQE before its tail store; the kernel gets each op once, as pushed; the owner reaps each completion once, with the kernel's result | 606 (+490 blocked) |
| `wake.c` (2.6, notify by MSG_RING) | real `uring.c` + `common.c`: `backend_notify`'s wake states, `reap`'s MSG_RING row, `wait`'s owed wake, open, close | notifier: notify three times (each posts its CQE from its own thread, as `IORING_REGISTER_SEND_MSG_RING` does, by the CQ's protocol). Owner: one reap meanwhile; once the notifier is done, one wait | no wake is lost: the owner's next wait after the notifies either finds a CQE or doesn't block (a notify skipped while one was posted is owed by the reap that took that one); notifies coalesce: at most two wake CQEs unreaped (two CQEs, which a third post would overrun) | 7 (+2 blocked) |
| `routing.c` (IOCP router epoch) | **a model** of `iocp.c` (Windows only) | router: two completions of driver d, one batch each, either repost possibly failing onto d's `pending`. Owner: close d (NULL store, wait out an odd `routing`, drain the port and `pending`, free), then open e on the same entry | nothing touches d after it is freed; each record is freed exactly once, by close (posted or pending) or by the router (an orphan); e never gets d's records | 29 |

The io_uring kernel thread runs beside the owner, as with SQPOLL, not only inside `io_uring_enter`: that is the least the driver may assume. The fake syscalls (`setup`, `register`, `enter`, `mmap`) are in `fake_ring.h`, which `ring.c` and `wake.c` share. Its CQ has one entry, smaller than a real kernel's, so the third CQE lands in a slot the owner may still be reading. The protocol is the same at any size.

`routing.c` is a model, not the real code. `iocp.c`'s protocol is woven through Win32 calls (`GetQueuedCompletionStatusEx`, `PostQueuedCompletionStatus`, `SwitchToThread`), and pulling it out would add single-use helpers to a file that only CI's Windows job compiles. Instead each atomic step in the model is `iocp.c`'s, with the same ordering, and the model quotes that line in a `// iocp.c:` comment. `check.sh` fails if any quoted line is missing from `iocp.c`, so the model can't drift from the code without notice. The OS's ports are modelled as seq_cst stacks: a port is a kernel object, and posting and dequeuing are syscalls.

### Mutants

A harness that can't fail proves nothing. Each mutant below is a `sed` on a copy of the sources (`check.sh`, `mutant` lines). GenMC must report it, and an edit that matches nothing fails the run. All 20 are caught:

| Harness | Mutant | GenMC reports |
|---|---|---|
| returns | `ratio_buf_return`'s CAS release → relaxed | race (the owner reads the node's id) |
| returns | `take_returns`'s exchange acquire → relaxed | race |
| returns | the give-back ignores CLOSED | assert (a node lost or followed past close) |
| returns | close leaves the stack NULL instead of CLOSED | assert (a give-back gives 0, then nothing frees it) |
| notify | notify without the table lock | race on the table slot |
| notify | notify skips the generation check | assert (the stale handle wakes the new driver) |
| notify | the model's eventfd add relaxed (the OS side, so the message check is live) | race on the message |
| ring | `submit`'s `sq_tail` store release → relaxed | race on an SQE |
| ring | `free_sqes`'s `sq_head` load acquire → relaxed | race (an SQE reused under the kernel) |
| ring | `reap`'s `cq_tail` load acquire → relaxed | race on a CQE |
| ring | `reap`'s `cq_head` store release → relaxed | race (the kernel overwrites a CQE being read) |
| ring | `free_sqes` counts one SQE more than is free | assert (an unconsumed op overwritten) |
| wake | a notify that finds one posted owes nothing (`NEXT_WAKE[WAKE_POSTED]` stays POSTED) | assert (the last wait blocks on an empty CQ) |
| wake | wait ignores the owed wake | assert (the same) |
| wake | every notify posts, no coalescing | assert (a third CQE with two unreaped) |
| routing | the batch's odd add seq_cst → relaxed | use after free |
| routing | close's NULL store seq_cst → release | use after free (store buffering: both sides need seq_cst) |
| routing | close doesn't wait out the odd batch | use after free |
| routing | the router skips the serial check | assert (e gets d's record) |
| routing | the batch's even add seq_cst → relaxed | use after free |

The first run caught a weak harness: `ring.c` had two CQEs, and the `cq_head` mutant survived, because the owner's next `sq_tail` store ordered its CQE reads before the kernel's next CQE anyway. With one CQE the kernel posts while the owner is still reaping, and the mutant is caught.

### Results

No bug was found: all five harnesses pass under RC11. Run once by hand under IMM (`--imm`, the hardware-level model), `returns.c`, `notify.c` and `routing.c` pass too (`returns.c` in 9 minutes), and `ring.c` ran out of its 10 minutes. IMM isn't part of `make genmc`.

### What is not covered

- **Bounds.** Two or three threads, two or three ids, two SQEs, one CQE, two router batches. Four give-backs instead of three would take most of an hour.
- **`routing.c` is a model** of `iocp.c`, kept in step with it only through the quoted lines.
- **The OS.** The kernel's side of io_uring, eventfd and IOCP ports are assumed to behave as the harnesses model them (acquire and release on the ring indices, seq_cst syscalls). The real `io_uring_enter` is a full barrier, which only adds ordering.
- **Reopen during a give-back.** The window CONTRACT.md §6 describes, where a driver opens on the slot between a give-back's two reads, isn't in `returns.c`. Its outcome (the old id misses the new serials and is dropped) rests on serials, a sequential argument.
- **The other backends' atomics.** `epoll.c`'s `chosen`, written once under the table lock, and kqueue's code, which has no lock-free part of its own.
- **Liveness.** Executions where the kernel thread falls behind are dropped (`__VERIFIER_assume`), not failed: GenMC checks safety only. `close`'s wait for a batch to end is not shown to terminate.
- **Weak CAS spurious failures** are left out (`cas.h`, see above).

### CI

The `genmc` job in `.github/workflows/driver.yml` builds GenMC v0.20.0 against Ubuntu 26.04's LLVM 20 (26.04 for kernel headers that know io_uring's 6.10 names), caches the build keyed by tag and LLVM, and runs `make -C sys genmc`. GenMC's `CMakeLists.txt` unsets `LLVM_DIR`, so `CMAKE_PREFIX_PATH` is what picks the LLVM; without it the build finds the runner's default LLVM.
