# typed: true
extend T::Sig

# Dropping `nil` from a sealed module expands it into the union of its
# subclasses. That must not make Sorbet suggest `T.must` for a value that can
# never be `nil`.

module AB
  extend T::Helpers
  sealed!
end

class A
  include AB
end

class B
  include AB
end

sig { params(a_b: T.any(A, B)).void }
def takes_a_or_b(a_b); end

sig { params(ab: AB).void }
def not_nilable(ab)
  takes_a_or_b(ab) # error: Expected `T.any(A, B)` but found `AB` for argument `a_b`
  T.let(ab, T.any(A, B)) # error: Argument does not have asserted type `T.any(A, B)`
end

sig { params(ab: T.nilable(AB)).void }
def nilable(ab)
  takes_a_or_b(ab) # error: Expected `T.any(A, B)` but found `T.nilable(AB)` for argument `a_b`
  T.let(ab, T.any(A, B)) # error: Argument does not have asserted type `T.any(A, B)`
end
