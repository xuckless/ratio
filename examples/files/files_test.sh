#!/usr/bin/env bash
# Rows: (size in bytes, block in KB). Each file of the size is copied, compared byte for byte, and
# read back; then the errors: a missing source, and a write over a file that exists.
set -euo pipefail
files=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
for row in "0 1" "1 1" "1023 1" "1024 1" "1025 1" "3000000 64" "5000000 1024"; do
    read -r size block <<< "$row"
    head -c "$size" /dev/urandom > "$dir/src"
    rm -f "$dir/dst"
    got=$("$files" copy "$dir/src" "$dir/dst" "$block" | cut -d' ' -f1-4)
    [[ $got == "files: copy $size bytes" ]] || { echo "copy $row: got '$got'" >&2; exit 1; }
    cmp "$dir/src" "$dir/dst" || { echo "copy $row: the copy differs" >&2; exit 1; }
    got=$("$files" read "$dir/dst" "$block" | cut -d' ' -f1-4)
    [[ $got == "files: read $size bytes" ]] || { echo "read $row: got '$got'" >&2; exit 1; }
done
# A copy over a longer file cuts it to the source's length.
head -c 10 /dev/urandom > "$dir/src"
"$files" copy "$dir/src" "$dir/dst" 1 > /dev/null
cmp "$dir/src" "$dir/dst" || { echo "copy over a longer file: it differs" >&2; exit 1; }
got=$("$files" write "$dir/written" 3 64 | cut -d' ' -f1-4)
[[ $got == "files: write 3145728 bytes" ]] || { echo "write: got '$got'" >&2; exit 1; }
[[ $(stat -c %s "$dir/written") == 3145728 ]] || { echo "write: wrong length" >&2; exit 1; }
if "$files" copy "$dir/missing" "$dir/dst" 2> "$dir/err"; then echo "a missing source copied" >&2; exit 1; fi
grep -q "files: copy:" "$dir/err" || { echo "a missing source: no error" >&2; exit 1; }
if "$files" write "$dir/written" 1 2> "$dir/err"; then echo "write over an existing file" >&2; exit 1; fi
echo "files: every copy is the same, every error said"
