# typed: true
# enable-suggest-unsafe: true

class A
  extend T::Sig

  sig { params(x: String).void }
  def requires_keyword(x:); end

  sig { params(blk: T.proc.params(a: A, kwargs: {x: Integer}).void).void }
  def self.yields_kwargs(&blk)
    yield A.new, x: 0
  end
end

# The yielded hash has no loc of its own, but the call that `&:requires_keyword` desugars to spans just the symbol, so
# this is edited.
A.yields_kwargs(&:requires_keyword)
#                ^^^^^^^^^^^^^^^^^ error: Expected `String` but found `Integer` for argument `x`
