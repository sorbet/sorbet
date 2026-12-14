#!/bin/bash

set -euo pipefail

arch="$(uname -m)"
if [ "$arch" != "x86_64" ]; then
  echo "VS Code extension tests require x86_64, but were run on $arch"
  exit 1
fi

if [ "${BUILDKITE_BRANCH:-}" != "master" ]; then
  if ! git diff --name-only "origin/master...HEAD" | grep -q '^vscode_extension/'; then
    echo "Skipping because there are no changes to vscode_extension/"

    # disabling for testing
    # exit 0
  fi
fi

# shellcheck source-path=SCRIPTDIR/..
source .buildkite/tools/with_backoff.sh

pushd vscode_extension

# Sometimes requests to https://registry.yarnpkg.com hit transient errors.
with_backoff yarn

# Create a temp dir for the vscode download, so that the `test` script invoked below doesn't
# unpack it in the project directory.
TMPDIR="$(mktemp -d /tmp/sorbet-vscode.XXXXXX)"

wget "https://update.code.visualstudio.com/1.78.2/linux-x64/stable" -O "$TMPDIR/vscode.tar.gz"
tar --no-same-owner -C "$TMPDIR" -xzf "$TMPDIR/vscode.tar.gz"

VSCODE_PATH="$TMPDIR/VSCode-linux-x64/code" xvfb-run -a yarn test

popd
