# typed: strict

# Only wraps an inner class, so this definition of `Outer` doesn't define any behavior. This file is stricter than the
# one that defines behavior, which would otherwise make it the canonical loc.
class Outer
  class Inner; end
end
