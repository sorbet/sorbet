# typed: strict

# Only wraps an inner module, so this definition doesn't define behavior. It's
# stricter than the RBI, so it becomes the canonical loc.
module DefinedInRbiFirst
  module Inner; end
end
