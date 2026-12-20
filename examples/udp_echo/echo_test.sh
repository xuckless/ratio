#!/usr/bin/env bash
# udp_echo serves, with GRO, the TOS and packet info on; each datagram comes back whole, alone,
# to its sender. Rows: a byte, a word, a QUIC-sized datagram, a GRO-sized one.
set -euo pipefail
server=$1
# Port 0: the server picks a free one and names it, so parallel runs never collide.
out=$(mktemp)
"$server" 0 > "$out" &
pid=$!
trap 'kill $pid; rm -f "$out"' EXIT
for _ in $(seq 100); do
    port=$(sed -n 's/^udp_echo: bound to 127.0.0.1:\([0-9]*\) .*/\1/p' "$out")
    [[ -n $port ]] && break
    sleep 0.05
done
exec 3<> "/dev/udp/127.0.0.1/$port"
for size in 1 5 1200 60000; do
    # Text, cut in bash: a pipe cut short by `head` would end the test on SIGPIPE (pipefail).
    sent=$(head -c "$size" /dev/urandom | base64 -w0)
    sent=${sent:0:size}
    # A datagram may be lost: send again until a reply comes.
    for _ in $(seq 50); do
        # One write, so one datagram: bash's printf may write a long one in pieces.
        printf %s "$sent" | dd bs=65536 count=1 iflag=fullblock status=none >&3
        got=$(timeout 1 dd bs=65536 count=1 status=none <&3 || true)
        [[ -n $got ]] && break
    done
    [[ $got == "$sent" ]] || { echo "udp_echo: $size bytes came back as ${#got}" >&2; exit 1; }
done
echo "udp_echo: every datagram came back whole"
