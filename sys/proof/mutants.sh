#!/bin/sh
# Mutation check of the WP proofs (docs/DRIVER_PROOFS.md, "Mutants"). Each row of TABLE
# (name, function, expected verdict, old, new; tab-separated, \n a newline in old and new) is
# one change to common.c, socket.c or a proof header (the one file the old text is in): OUT/name
# gets a copy of sys/ with it, and `make prove` of that one function, in the Bytes model if it is
# written bytes:function, split if split:function, socket.c's run if socket:function. killed: some goal failed, as it
# must. survived: every goal still proved, so the contract misses the change. Fails if any
# verdict differs from the table's, or a pattern isn't found exactly once in all those files.
# Usage, from sys/: proof/mutants.sh OUT TABLE PARALLEL MAKE_ARGS...
set -e
out=$1; table=$2; par=$3; shift 3
rm -rf "$out"; mkdir -p "$out"
bad=0
while IFS='	' read -r name fct expect old new; do
    case "$name" in ''|'#'*) continue;; esac
    m=$out/$name; mkdir -p "$m"
    cp -r ./*.c ./*.h ./Makefile ./proof "$m"/
    OLD=$old NEW=$new perl -0777 -e '
        ($o, $n) = map { s/\\n/\n/gr } @ENV{qw(OLD NEW)};
        for $f (@ARGV) { open F, "<", $f or die; $t{$f} = <F>; $c += () = $t{$f} =~ /\Q$o\E/g; $in = $f if $t{$f} =~ /\Q$o\E/ }
        die "pattern found $c times\n" if $c != 1;
        $t{$in} =~ s/\Q$o\E/$n/; open F, ">", $in or die; print F $t{$in}' "$m/common.c" "$m/socket.c" $(find "$m/proof/include" -name '*.h') ||
        { echo "$name: bad pattern"; bad=1; rm -rf "$m"; continue; }
    case "$fct" in
    bytes:*) echo "$name ${fct#*:} $expect PROVE_FCT= PROVE_BYTES_FCT=${fct#*:} PROVE_SPLIT_FCT= PROVE_SOCKET_FCT=";;
    split:*) echo "$name ${fct#*:} $expect PROVE_FCT= PROVE_BYTES_FCT= PROVE_SPLIT_FCT=${fct#*:} PROVE_SOCKET_FCT=";;
    socket:*) echo "$name ${fct#*:} $expect PROVE_FCT= PROVE_BYTES_FCT= PROVE_SPLIT_FCT= PROVE_SOCKET_FCT=${fct#*:}";;
    *) echo "$name $fct $expect PROVE_FCT=$fct PROVE_BYTES_FCT= PROVE_SPLIT_FCT= PROVE_SOCKET_FCT=";;
    esac >> "$out/list"
done < "$table"
# Each mutant proved on its own, PARALLEL at once; its verdict line in OUT/name/verdict.
export MAKE_ARGS="$*"
cut -d' ' -f1 "$out/list" | xargs -P "$par" -I{} sh -c '
    set -- $(grep "^{} " "$0/list")
    m=$0/$1
    make -s -C "$m" prove OUT=build "$4" "$5" "$6" "$7" PROVE_LEMMAS= $MAKE_ARGS >/dev/null 2>&1 || true
    goals=$(cat "$m"/build/prove-*.log 2>/dev/null | sed -n "s/.*Proved goals: *//p")
    case "$goals" in
    *" / "*) [ "${goals%% /*}" = "${goals##*/ }" ] && got=survived || got=killed;;
    *) got=error;;
    esac
    fails=$(sed -n "s/^\[wp\] \[[A-Za-z]*\] [a-z]*_[a-z0-9_]*_\(ensures\|assert\|requires\|assigns\|call\|loop\|terminates\|exits\)\([a-z0-9_]*\).*/\1\2/p" "$m"/build/prove-*.log | sort -u | tr "\n" " ")
    [ "$got" = "$3" ] && mark= || mark=" UNEXPECTED"
    printf "%s\t%s\t%s\t%s\t%s%s\n" "$1" "$2" "$got" "$goals" "$fails" "$mark" > "$m/verdict"
' "$out"
for name in $(cut -d' ' -f1 "$out/list"); do
    cat "$out/$name/verdict"
    grep -q UNEXPECTED "$out/$name/verdict" && bad=1
done
exit $bad
