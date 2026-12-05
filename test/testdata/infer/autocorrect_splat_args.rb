# typed: true

class Paths
  extend T::Sig

  sig { params(x: Integer).void }
  def takes_int(x); end

  sig { params(a: Integer, force: T::Boolean, blk: T.nilable(T.proc.void)).void }
  def kw(a, force:, &blk); end

  sig { params(force: T::Boolean, blk: T.nilable(T.proc.void)).void }
  def kw_only(force:, &blk); end

  sig { params(x: Integer).void }
  def takes_kw(x:); end

  sig { params(blk: T.proc.params(paths: Paths, kwargs: {x: T.nilable(Integer)}).void).void }
  def self.yields_kwargs(&blk); end

  sig { params(n: T.nilable(Integer), blk: T.proc.void).void }
  def example(n, &blk)
    # The arguments of a call with a splat have empty locs, so these are left alone.
    takes_int(*[n]) # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
    kw(*[1]) # error: Missing required keyword argument `force`
    kw(*[1], &blk) # error: Missing required keyword argument `force`
    # Sorbet sees no arguments, so the labels would go next to or inside the splat or block pass. These are left alone.
    kw_only(*[]) # error: Missing required keyword argument `force`
    kw_only(&blk) # error: Missing required keyword argument `force`
    kw_only &blk # error: Missing required keyword argument `force`
    kw_only(&:to_s) # error: Missing required keyword argument `force`
    # A keyword argument with no loc of its own has its error on the whole call, so these are left alone.
    h = {x: n}
    takes_kw(**h) # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
    takes_kw(h) # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
    # `T.must` around the symbol of a block pass would not check the yielded value, so this is left alone.
    Paths.yields_kwargs(&:takes_kw) # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
    # These are edited.
    takes_int(n) # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
    kw(1, &blk) # error: Missing required keyword argument `force`
    kw_only {} # error: Missing required keyword argument `force`
  end
end
