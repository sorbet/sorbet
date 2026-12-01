#!/bin/bash

set -e

mode="fix"
show_diff=false

while getopts 'tdi' opt; do
    case "$opt" in
        t)
            mode="test"
            ;;
        d)
            show_diff=true
            ;;
        i)
            mode="install"
            ;;
        *)
            break
            ;;
    esac
done

shift $((OPTIND - 1))

if [ "$mode" = "install" ]; then
    if [ "$#" -ne 0 ]; then
        echo "Usage: [PREFIX=<directory>] $0 -i" >&2
        exit 2
    fi

    prefix="${PREFIX:-$HOME/.local}"
    if [[ "$prefix" != /* ]]; then
        prefix="$PWD/$prefix"
    fi
fi

cd "$(dirname "$0")/../.."

# `--config=dev` builds go to their own output directory. Build clang-format
# in that configuration after one, so that formatting doesn't make Bazel
# discard its analysis cache or point `bazel-bin` at the `--config=dbg`
# outputs.
case "$(readlink bazel-bin 2> /dev/null || true)" in
  *-dbg-dev/bin)
    config="--config=dev"
    ;;
  *)
    config="--config=dbg"
    ;;
esac

bazel_args=(
  "--ui_event_filters=-info,-stdout,-stderr"
  "--noshow_progress"
  "$config"
)
./bazel build "${bazel_args[@]}" //tools:clang-format >&2

if [ "$mode" = "install" ]; then
    output_base="$(./bazel info "$config" output_base)"
    set -x
    mkdir -p "$prefix/bin"
    # Copy the LLVM binary itself; the Bazel target is a runfiles launcher.
    cp "$output_base/external/llvm_toolchain_22_1_3_llvm/bin/clang-format" "$prefix/bin/clang-format"
    exit 0
fi

if [ "$#" -ne 0 ]; then
    cxx_src=("$@")
else
    # shellcheck disable=SC2207
    cxx_src=(
        $(git ls-files -c -m -o --exclude-standard -- '*.cxx' '*.cc' '*.h' '*.c' | \
              grep -v ^third_party/
        )
    )
fi

misformatted=()
diffs=""

# Shellcheck can't see that this is called by trap I guess?
# shellcheck disable=SC2329
cleanup() {
    for src in "${cxx_src[@]}"; do
        rm -f "$src.formatted"
    done
}

trap cleanup EXIT

## uncomment the line below to dump format
#clang-format -style=file -dump-config

for src in "${cxx_src[@]}"; do
    bazel-bin/tools/clang-format -style=file "$src" > "$src.formatted"
    if ! cmp -s "$src" "$src.formatted"; then
        misformatted=("${misformatted[@]}" "$src")
        if [ "$mode" = "fix" ]; then
            cp "$src.formatted" "$src"
        elif [ "$show_diff" = "true" ]; then
            diffs+=$'\n'"$(diff -u --label "a/$src" --label "b/$src" "$src" "$src.formatted" | head -n 200 || true)"
        fi
    fi

    rm -f "$src.formatted"
done

if [ "${#misformatted[@]}" -eq 0 ]; then
    exit 0
fi

if [ "$mode" = "fix" ]; then
    echo "Formatted the following files:" >&2
    for src in "${misformatted[@]}"; do
        echo "$src" >&2
    done

    if [ "${EMIT_SYNCBACK:-}" != "" ]; then
        echo '### BEGIN SYNCBACK ###'
        for file in "${misformatted[@]}"; do
            echo "$file"
        done
        echo '### END SYNCBACK ###'
    fi
else
    echo "Some c++ files need to be formatted! Please run:"
    echo ""
    echo '```sh'
    if [ "${#misformatted[@]}" -eq 1 ]; then
        # Single file - put everything on one line
        echo "./tools/scripts/format_cxx.sh ${misformatted[0]}"
    else
        # Multiple files - use multi-line format
        echo "./tools/scripts/format_cxx.sh \\"
        for i in "${!misformatted[@]}"; do
            if [ "$i" -eq $((${#misformatted[@]} - 1)) ]; then
                echo "  ${misformatted[$i]}"
            else
                echo "  ${misformatted[$i]} \\"
            fi
        done
    fi
    echo '```'
    if [ -n "$diffs" ]; then
        diff_lines="$(wc -l <<< "$diffs")"
        if [ "$diff_lines" -le 20 ]; then
            echo ""
            echo '```diff'"$diffs"$'\n''```'
        fi
    fi
fi


exit 1
