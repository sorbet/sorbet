# typed: true

class Parent
  extend T::Sig

  sig { params(x: Integer).void }
  def takes_int(x); end

  sig { params(a: Integer, force: T::Boolean).void }
  def kw(a, force:); end
end

class Child < Parent
  extend T::Sig

  sig { params(x: T.nilable(Integer)).void }
  def takes_int(x)
    # The arguments of a bare `super` have empty locs, so this is left alone.
    super # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
    # This is edited.
    super(x) # error: Expected `Integer` but found `T.nilable(Integer)` for argument `x`
  end

  sig { params(a: Integer).void }
  def kw(a)
    # The arguments of a bare `super` have empty locs, so this is left alone.
    super # error: Missing required keyword argument `force`
    # This is edited.
    super(a) # error: Missing required keyword argument `force`
  end
end
