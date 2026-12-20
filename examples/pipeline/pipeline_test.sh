#!/usr/bin/env bash
# Rows: (count, producers). The sum of squares of 1..=n is n(n+1)(2n+1)/6, and each producer's
# numbers arrive in the order it sent them.
set -euo pipefail
pipeline=$1
for row in "1 1" "1000 1" "1000 4" "100000 16"; do
    read -r n producers <<< "$row"
    want="pipeline: count $n producers $producers sum of squares $((n * (n + 1) * (2 * n + 1) / 6)) in order true"
    got=$("$pipeline" "$n" "$producers")
    [[ $got == "$want" ]] || { echo "pipeline $row: got '$got', want '$want'" >&2; exit 1; }
done
echo "pipeline: every row adds up, in order"
