# typed: true

module RbiSingleton
  # Commented out because it crashes: namer expects a `class << self` on this namespace to be
  # isolated along with its enclosing definition, but behavior in RBI files doesn't count yet.
  # class << self
  #   sig { returns(Integer) }
  #   def helper; end
  # end
end
