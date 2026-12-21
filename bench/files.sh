#!/bin/sh
# Sequential file I/O through ratio (examples/files): a 1 GiB file written and read in 1 MiB
# blocks, one block in flight, on io_uring and on epoll (whose file ops are the blocking call,
# inline: THROUGHPUT_NERFS.md #31). ROUNDS interleaved rounds after a warm-up of one of each,
# pinned to CPU 2 (a P-core). DIR's page cache stays warm: on tmpfs it is the file. One CSV line
# per run on stdout: round,backend,dir,mb_per_s,cpu_ms_per_mb (CPU: perf's task-clock, io_uring's
# kernel workers included). The file is deleted at the end.
#
#   bazel build -c opt //examples/files && sh bench/files.sh bazel-bin/examples/files/files DIR > bench/results-files.csv
set -u
BIN=${1:?usage: files.sh path/to/files DIR}
DIR=${2:?usage: files.sh path/to/files DIR}
ROUNDS=${ROUNDS:-5}
MB=${MB:-1024}
FILE=$DIR/ratio-bench-file
trap 'rm -f "$FILE"' EXIT INT TERM

# One run: its MB/s and CPU ms per MB, from the program's seconds and perf's task-clock.
run() {
    backend=$1 dir=$2
    [ "$dir" = write ] && rm -f "$FILE"
    out=$(RATEV_BACKEND=$backend perf stat -x, -e task-clock -o /dev/stderr taskset -c 2 "$BIN" "$dir" "$FILE" \
        $([ "$dir" = write ] && echo "$MB") 1024 2>&1)
    seconds=$(echo "$out" | awk '/^files:/ { print $6 }')
    cpu=$(echo "$out" | awk -F, '/task-clock/ { print $1 }')
    echo "$out" | grep -q '^files:' || { echo "$backend $dir failed: $out" >&2; exit 1; }
    awk -v s="$seconds" -v c="$cpu" -v mb="$MB" 'BEGIN { printf "%.0f,%.3f\n", mb / s, c / mb }'
}

for backend in uring epoll; do run $backend write > /dev/null; run $backend read > /dev/null; done
echo "round,backend,dir,mb_per_s,cpu_ms_per_mb"
for r in $(seq 1 "$ROUNDS"); do
    for point in uring,write uring,read epoll,write epoll,read; do
        backend=${point%,*} dir=${point#*,}
        echo "$r,$backend,$dir,$(run "$backend" "$dir")"
    done
done
