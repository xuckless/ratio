#!/usr/bin/env bash
# rust_echo serves, and echo_load_rs (proved) loads it for a second: both checked, every byte.
set -euo pipefail
server=$1 client=$2
port=$((20000 + $$ % 20000))
"$server" "$port" > /dev/null &
pid=$!
trap 'kill $pid' EXIT
for _ in $(seq 100); do
    (exec 3<>/dev/tcp/127.0.0.1/$port) 2> /dev/null && break
    sleep 0.05
done
# conns size MB/s msgs/s spread
read -r conns size mbs _ spread < <("$client" "$port" 4 1024 1)
echo "rust_echo: $conns × $size B: $mbs MB/s, spread $spread"
[[ $spread != inf ]] && awk -v m="$mbs" 'BEGIN { exit !(m > 0) }'
