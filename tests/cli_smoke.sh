#!/bin/sh
# Ingest a few points through the CLI, reopen, read them back.
set -eu
pulse="$1"
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
printf '%s\n' \
    '# metric job ts value tags' \
    'gpu_temp job-1 3000000000 68.5 node=n1' \
    'gpu_temp job-1 1000000000 67 node=n1' \
    'gpu_temp - 2000000000 40 node=n2' \
    'cpu_util job-1 1000000000 0.5' > "$dir/in.txt"
"$pulse" ingest "$dir/db" "$dir/in.txt" --no-sync
out=$("$pulse" read "$dir/db" gpu_temp --job job-1 --relative)
expected='gpu_temp job-1 0 67 node=n1
gpu_temp job-1 2000000000 68.5 node=n1'
[ "$out" = "$expected" ] || { echo "got:"; echo "$out"; exit 1; }
"$pulse" stats "$dir/db" | grep -q 'points      4 on disk'
! "$pulse" ingest "$dir/db" /dev/stdin <<IN 2>/dev/null
bad line
IN
