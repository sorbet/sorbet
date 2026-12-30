cd test/cli/package-top-level-inheritance || exit 1

../../../main/sorbet --silence-dev-message --sorbet-packages . 2>&1

# Focusing `Main::A` leaves `Main` out of the closure, so `Main::OuterWidget` is never read. `Main::A` doesn't import
# `Main`, so `Main::OuterWidget` is an import error either way.
echo '--- package-directed, focused on Main::A ---'
../../../main/sorbet --silence-dev-message --sorbet-packages --experimental-package-directed \
  --focus-package=Main::A . 2>&1
