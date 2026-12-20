#!/bin/sh
# Runs a command in the framac/frama-c:33.0 image (Frama-C 33.0, Alt-Ergo 2.6.2), as CI's prove
# job does, with sys/ mounted as its working directory:
#     proof/box.sh make prove prove-vacuity mutants
# The container stays inside a systemd scope capped at BOX_MEM (default 10G) and no swap, in
# ratio.slice when it exists: past the cap the prover dies, not the machine. --cgroups=split
# keeps podman's own processes in that scope too. The mount is :z, shared, so two boxes can run
# on one sys/ at once: :Z would relabel it away from the first.
sys=$(cd "$(dirname "$0")/.." && pwd)
mem=${BOX_MEM:-10G}
slice=$(systemctl --user cat ratio.slice >/dev/null 2>&1 && echo --slice=ratio.slice)
exec systemd-run --user $slice --scope -q -p MemoryMax="$mem" -p MemorySwapMax=0 \
    podman run --rm --cgroups=split --user root -e HOME=/root -e OPAMROOT=/home/opam/.opam \
    --memory="$mem" --memory-swap="$mem" -v "$sys":/w:z -w /w docker.io/framac/frama-c:33.0 \
    sh -c 'why3 config detect >/dev/null 2>&1; "$@"' box "$@"
