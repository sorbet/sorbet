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
  run_sorbet original "$1"
  echo "====second run (warm cache)===="
  run_sorbet original "$1"
}

# Only the original parser reports an error for an anonymous rest parameter in a block.
run_twice anonymous_block_param.rb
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
for file in "${fixtures[@]}"; do
  run_twice "$file"
done

echo "====Prism: cold and warm diagnostics must match===="
for file in "${fixtures[@]}"; do
  run_sorbet prism "$file" > "$dir/cold"
  run_sorbet prism "$file" > "$dir/warm"
  diff -u "$dir/cold" "$dir/warm"
  # Snapshot just the diagnostic headers; the diff above checks their full text.
  grep -F 'https://srb.help/' "$dir/cold"
done
