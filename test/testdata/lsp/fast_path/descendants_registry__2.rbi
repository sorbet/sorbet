# typed: strict

# Without `--sorbet-packages` or `--descendants-registry-filename`, registrations may be in any RBI file.
T::Descendants.register(Parent, {})
