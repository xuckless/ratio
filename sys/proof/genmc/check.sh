#!/bin/sh
# make -C sys genmc: model-checks the driver's lock-free code with GenMC (RC11), then
# checks that each harness catches its mutants (docs/DRIVER_PROOFS.md, "Concurrency"). Fails if a
# harness finds an error, a mutant survives or runs out of time, a mutant's edit matches
# nothing, or routing.c's quoted iocp.c lines are gone from iocp.c.
#
#   GENMC=~/.local/src/genmc/Release/bin/genmc make -C sys genmc
#   GENMC_TIMEOUT=600 (seconds per run), GENMC_ONLY=ring (one harness and its mutants)
set -u
GENMC=${GENMC:-genmc}
TIMEOUT=${GENMC_TIMEOUT:-600}
here=$(cd "$(dirname "$0")" && pwd)
sys=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
failed=0

# GenMC's function inliner never finishes on uring.c with common.c: it stays off for all.
# GenMC on harness $1 (genmc dir $2, driver sources $3): "ok", "error" (GenMC found one),
# "timeout" or "broken" (it didn't compile or run), its output in $work/out.
check() {
    out=$work/out
    (cd "$2" && timeout "$TIMEOUT" "$GENMC" --rc11 --disable-estimation --disable-function-inliner -- -std=c11 -DRATIO_TEST_HOOKS -I"$3" -include cas.h "$1.c") >"$out" 2>&1
    status=$?
    if [ $status -eq 124 ]; then echo timeout
    elif grep -q '^No errors were detected' "$out"; then echo ok
    elif grep -q '^Error: ' "$out"; then echo error
    else echo broken
    fi
}

# The model's quoted lines, each still in iocp.c.
grep '// iocp.c: ' "$here/routing.c" | sed 's#^ *// iocp.c: ##' | while IFS= read -r line; do
    grep -qF -- "$line" "$sys/iocp.c" || { echo "routing.c quotes a line iocp.c no longer has: $line"; exit 1; }
done || failed=1

only=${GENMC_ONLY:-}
for h in returns notify ring wake routing; do
    [ -z "$only" ] || [ "$only" = "$h" ] || continue
    result=$(check $h "$here" "$sys")
    printf '%-8s %-40s %s\n' "$h" "$([ $h = routing ] && echo '(the model)' || echo '(the real code)')" "$result"
    [ "$result" = ok ] || { failed=1; cat "$work/out" | tail -n 40; }
done

# mutant HARNESS FILE SED WHAT: FILE (under sys/, or the harness dir's) edited by SED must
# make HARNESS fail.
mutant() {
    [ -z "$only" ] || [ "$only" = "$1" ] || return 0
    copy=$work/sys
    rm -rf "$copy" && mkdir -p "$copy/proof" && cp "$sys"/*.c "$sys"/*.h "$copy" && cp -r "$here" "$copy/proof/genmc"
    target=$copy/$2
    [ -f "$target" ] || target=$copy/proof/genmc/$2
    sed "$3" "$target" >"$work/edited" && mv "$work/edited" "$target.new"
    if cmp -s "$target" "$target.new"; then
        printf '%-8s %-40s %s\n' "$1" "$4" "EDIT MATCHED NOTHING"
        failed=1
        return
    fi
    mv "$target.new" "$target"
    result=$(check "$1" "$copy/proof/genmc" "$copy")
    [ "$result" = error ] && verdict="caught: $(grep -m1 '^Error: ' "$work/out" | cut -c8-)" || { verdict="NOT CAUGHT ($result)"; failed=1; }
    printf '%-8s %-40s %s\n' "$1" "$4" "$verdict"
}

mutant returns common.c 's/r, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;/r, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 0;/' "give-back's CAS relaxed"
mutant returns common.c 's/__atomic_exchange_n(&table\[d->slot\].returns, then, __ATOMIC_ACQUIRE)/__atomic_exchange_n(\&table[d->slot].returns, then, __ATOMIC_RELAXED)/' "owner's exchange relaxed"
mutant returns common.c 's/if (r->next == CLOSED) {/if (0) {/' "give-back ignores CLOSED"
mutant returns common.c 's/take_returns(d, CLOSED);/take_returns(d, NULL);/' "close leaves the stack open"
mutant notify common.c '/^int ratio_driver_notify/,/^}/{/lock_table();/d;}' "notify without the table lock"
mutant notify common.c 's/d \&\& table\[slot\].generation == generation ? backend_notify/d ? backend_notify/' "notify skips the generation"
mutant notify memory_backend.h 's/wakes, 1, __ATOMIC_SEQ_CST/wakes, 1, __ATOMIC_RELAXED/' "the model's wake relaxed (OS side)"
mutant ring uring.c 's/__atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELEASE)/__atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELAXED)/' "sq_tail store relaxed"
mutant ring uring.c 's/(d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE))/(d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_RELAXED))/' "sq_head load relaxed"
mutant ring uring.c 's/__atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE)/__atomic_load_n(d->cq_tail, __ATOMIC_RELAXED)/' "cq_tail load relaxed"
mutant ring uring.c 's/__atomic_store_n(d->cq_head, head, __ATOMIC_RELEASE)/__atomic_store_n(d->cq_head, head, __ATOMIC_RELAXED)/' "cq_head store relaxed"
mutant ring uring.c 's/return d->sq_entries - (d->sq_local_tail/return d->sq_entries + 1 - (d->sq_local_tail/' "one SQE more than is free"
mutant wake uring.c 's/\[WAKE_POSTED\] = WAKE_OWED,/[WAKE_POSTED] = WAKE_POSTED,/' "a skipped notify owes nothing"
mutant wake uring.c 's/int rest = submit(d, d->rewake ? 0 : min_complete,/int rest = submit(d, min_complete,/' "wait ignores the owed wake"
mutant wake uring.c 's/if (was != WAKE_NONE) return 0;/if (0) return 0;/' "every notify posts"
mutant routing routing.c '0,/^ *__atomic_add_fetch(&routing/{/^ *__atomic_add_fetch(&routing/s/__ATOMIC_SEQ_CST/__ATOMIC_RELAXED/;}' "odd (batch start) add relaxed"
mutant routing routing.c 's/__atomic_store_n(&ports\[0\], NULL, __ATOMIC_SEQ_CST);/__atomic_store_n(\&ports[0], NULL, __ATOMIC_RELEASE);/' "close's NULL store release"
mutant routing routing.c 's/    while (batch % 2 \&\& /    while (0 \&\& /' "close doesn't wait out the batch"
mutant routing routing.c '/^ *if (d \&\& d->serial != io->serial) d = NULL;/d' "router skips the serial"
mutant routing routing.c '/post(d, io);/,/free_orphan(orphans)/s/^\( *\)__atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST)/\1__atomic_add_fetch(\&routing, 1, __ATOMIC_RELAXED)/' "even (batch end) add relaxed"

exit $failed
