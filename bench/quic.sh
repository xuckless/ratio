#!/bin/sh
# QUIC-sized datagrams through the driver (bench/driver_quic.c): io_uring and epoll, sending and
# receiving, single / batch / gso, ROUNDS interleaved rounds (the order rotated by one each round)
# after WARM seconds of every CPU spinning, so the package is at its sustained power. The measured
# process on CPU 2 (a P-core), its helper on the E-cores 16-27. One CSV line per run on stdout:
# round,backend,dir,mode,datagrams_per_s,mb_per_s,cpu_ms_per_mb.
#
#   make -C sys && cc -O2 -Isys -o build/driver_quic bench/driver_quic.c sys/build/libratio_driver.a -lpthread
#   sh bench/quic.sh build/driver_quic > bench/results-quic.csv
set -u
BIN=${1:?usage: quic.sh path/to/driver_quic}
WARM=${WARM:-40}
ROUNDS=${ROUNDS:-5}
SECONDS_EACH=${SECONDS_EACH:-4}
PORT=${PORT:-47000}
pids=""
cleanup() { for p in $pids; do kill "$p" 2>/dev/null; done; wait 2>/dev/null; }
trap cleanup EXIT INT TERM

for c in $(seq 0 $(($(nproc) - 1))); do taskset -c "$c" sh -c 'while :; do :; done' & pids="$pids $!"; done
sleep "$WARM"
cleanup
pids=""

POINTS="uring,send,single uring,send,batch uring,send,gso uring,recv,single uring,recv,batch uring,recv,gso
epoll,send,single epoll,send,batch epoll,send,gso epoll,recv,single epoll,recv,batch epoll,recv,gso"
echo "round,backend,dir,mode,datagrams_per_s,mb_per_s,cpu_ms_per_mb"
for r in $(seq 1 "$ROUNDS"); do
    for point in $POINTS; do
        backend=${point%%,*} rest=${point#*,}
        dir=${rest%%,*} mode=${rest#*,}
        helper=sink; [ "$dir" = recv ] && helper=blast
        PORT=$((PORT + 2)) # a fresh pair each run: no bind racing the last run's close
        taskset -c 16-27 "$BIN" "$helper" "$PORT" $((SECONDS_EACH + 2)) & h=$!
        pids="$h"
        sleep 0.3
        line=$(RATIO_BACKEND=$backend taskset -c 2 "$BIN" "$dir" "$PORT" "$mode" "$SECONDS_EACH")
        kill "$h" 2>/dev/null; wait "$h" 2>/dev/null
        pids=""
        echo "$r,$backend,$dir,$mode,$(echo "$line" | cut -d' ' -f3- | tr ' ' ,)"
    done
    # Rotate by one: each point starts a round in another place.
    POINTS="$(echo $POINTS | cut -d' ' -f2-) $(echo $POINTS | cut -d' ' -f1)"
done
