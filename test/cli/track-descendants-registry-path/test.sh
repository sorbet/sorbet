cd test/cli/track-descendants-registry-path || exit 1

echo "--- registry path"
../../../main/sorbet --silence-dev-message --censor-for-snapshot-tests --max-threads=0 \
  --descendants-registry-filename=lib/registry.rbi . 2>&1

echo "--- registry file name doesn't match the path"
../../../main/sorbet --silence-dev-message --censor-for-snapshot-tests --max-threads=0 \
  --descendants-registry-filename=registry.rbi . 2>&1

echo "--- leading ./"
../../../main/sorbet --silence-dev-message --max-threads=0 \
  --descendants-registry-filename=./lib/registry.rbi . 2>&1

echo "--- not an RBI file"
../../../main/sorbet --silence-dev-message --max-threads=0 \
  --descendants-registry-filename=lib/registry.rb . 2>&1

echo "--- --descendants-registry-ignore-tracking-in-tests without --sorbet-packages"
../../../main/sorbet --silence-dev-message --max-threads=0 \
  --descendants-registry-ignore-tracking-in-tests . 2>&1
