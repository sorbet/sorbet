# typed: true

module RbiNamespaceOnly
  X = T.let(1, Integer)

  class Thing
    sig { void }
    def thing; end
  end
end
