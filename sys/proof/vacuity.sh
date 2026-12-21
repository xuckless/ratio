#!/bin/sh
# Vacuity probe: a copy of sys/ with `//@ assert vacuity: \false;` first in the body of each
# function named, in FILE or a proof header (proof/include); in each of its bodies, as socket.c has
# one under _WIN32 too. WP must prove none: one proved would
# mean that function's requires (with WP's memory model) are contradictory, so all its proofs
# hold vacuously.
# Usage, from sys/: proof/vacuity.sh OUT FILE FRAMA_C_COMMAND... -- FUNCTION...
set -e
out=$1; file=$2; shift 2
cmd=""
while [ "$1" != "--" ]; do cmd="$cmd $1"; shift; done
shift
dir=$out/vacuity
rm -rf "$dir"; mkdir -p "$dir"
cp -r ./*.c ./*.h ./proof "$dir"
fns=$(echo "$@" | tr ' ' ',')
awk -v fns="$fns" -v dir="$dir" '
    BEGIN { n = split(fns, f, ","); for (i = 1; i <= n; i++) left[f[i]] = 1 }
    { out = dir "/" FILENAME; print > out; for (g in left) if ($0 ~ ("[ *]" g "\\(.*\\) \\{$")) { print "    //@ assert vacuity: \\false;" > out; found[g] = 1 } }
    END { for (g in left) if (!found[g]) { print "vacuity: no body for " g > "/dev/stderr"; bad = 1 } exit bad }' "$file" $(find proof/include -name '*.h')
(cd "$dir" && $cmd "$file" -wp-fct "$fns" -wp-prop=vacuity -wp-no-rte) > "$dir/vacuity.log" 2>&1
grep -E '^\[wp\] \[[A-Za-z]+\] [a-z]*_.*_assert|Proved goals' "$dir/vacuity.log" | sed 's/ (.*//'
probes=$(grep -c '^\[wp\] \[[A-Za-z]*\] [a-z]*_.*_assert' "$dir/vacuity.log" || true)
[ "$probes" -eq $# ] || { echo "vacuity: $probes probes for $# functions"; exit 1; }
grep -Eq 'Proved goals: +0 / ' "$dir/vacuity.log" || { echo "vacuity: a probe proved \\false"; exit 1; }
