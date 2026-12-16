#!/bin/bash
set -euo pipefail

dir=$(mktemp -d)
cleanup() {
    rm -r "$dir"
}
trap cleanup EXIT

run_sorbet() {
  local parser="$1" file="$2"
  if main/sorbet --censor-for-snapshot-tests \
    --silence-dev-message \
    --parser="$parser" \
    --cache-dir "$dir/$parser" \
    "test/cli/errors-skip-cache/$file" \
    2>&1
  then
    echo "Expected $parser to report errors in $file" >&2
    exit 1
  fi
}

run_twice() {
  echo "====first run (cold cache)===="
  run_sorbet "$@"
  echo "====second run (warm cache)===="
  run_sorbet "$@"
}

fixtures=(
  atoi.rb
  attributes.rb
  block_arg.rb
  constant_reassignment.rb
  props.rb
  sclass.rb
  type_members.rb
  unsupported_nodes.rb
)

for parser in original prism; do
  echo "====parser: $parser===="
  # Only the original parser reports an error for an anonymous rest parameter in a block.
  if [[ "$parser" == original ]]; then
    run_twice "$parser" anonymous_block_param.rb
  fi
  for file in "${fixtures[@]}"; do
    run_twice "$parser" "$file"
  done
done
