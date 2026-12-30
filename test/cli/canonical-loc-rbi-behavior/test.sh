#!/bin/bash

# The canonical loc is the last one listed. The RBI must be loaded first, which
# a testdata test can't arrange, so pass the files in order here.
main/sorbet --silence-dev-message --censor-for-snapshot-tests --print=symbol-table --max-threads=0 \
  test/cli/canonical-loc-rbi-behavior/rbi_first.rbi \
  test/cli/canonical-loc-rbi-behavior/stricter.rb 2>&1 |
  grep -E '^  (module|class) ::(<Class:)?DefinedInRbiFirst'
