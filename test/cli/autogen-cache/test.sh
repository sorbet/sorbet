#!/bin/bash
set -euo pipefail

dir=$(mktemp -d)
trap 'rm -r "$dir"' EXIT

mkdir "$dir/cache"
echo 'class A; end' > "$dir/input.rb"

run_sorbet() {
  if ! main/sorbet --silence-dev-message --counters --cache-dir "$dir/cache" \
    --stop-after=namer -p autogen "$dir/input.rb" > "$dir/autogen.txt" 2> "$dir/stderr.txt"; then
    cat "$dir/stderr.txt"
    exit 1
  fi
  grep 'cache\.\(aborted\|committed\|publish_success\|publish_failed\)\|types\.input\.files\.kvstore\.\(miss\|hit\|write\)' "$dir/stderr.txt"
  if [[ -f "$dir/original.mdb" && ! "$dir/cache/data.mdb" -ef "$dir/original.mdb" ]]; then
    echo 'Autogen replaced the shared database instead of updating it in place'
    exit 1
  fi
}

echo '====first run (cold cache)===='
run_sorbet
ln "$dir/cache/data.mdb" "$dir/original.mdb"

echo '====second run (warm cache)===='
run_sorbet

echo 'class B; end' >> "$dir/input.rb"
echo '====first after change (cache miss)===='
run_sorbet

echo '====second after change (warm cache)===='
run_sorbet
