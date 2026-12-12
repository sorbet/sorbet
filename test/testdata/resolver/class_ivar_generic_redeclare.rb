# typed: true

class A
  extend T::Generic
  Elem = type_member

  @x = T.let(nil, T.nilable(Elem))
  @x = T.let(nil, T.nilable(Elem))
end
