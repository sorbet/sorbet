# typed: strict

# Only wraps an inner class, so this definition of `Outer` doesn't define any behavior. Being stricter and later than
# the file that defines behavior would otherwise make it the canonical loc.
class Outer
  class Inner; end
end
