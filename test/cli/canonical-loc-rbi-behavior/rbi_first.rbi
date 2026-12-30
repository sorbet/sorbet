# typed: true

# The first definition of `DefinedInRbiFirst`, so it starts out as the
# canonical loc. RBI files are never loaded, so its behavior doesn't keep it
# canonical when a stricter Ruby file defines the constant too.
module DefinedInRbiFirst
  sig { void }
  def from_rbi; end
end
