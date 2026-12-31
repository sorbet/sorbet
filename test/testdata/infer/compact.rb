# typed: true

T.assert_type!(
  [1, nil].compact,
  T::Array[Integer],
)

T.assert_type!(
  [1, 2, 3].compact,
  T::Array[Integer],
)

T.assert_type!(
  [[1], nil].compact,
  T::Array[[Integer]],
)

nilable_values = T.let({a: 1, b: nil}, T::Hash[Symbol, T.nilable(Integer)])
T.reveal_type(nilable_values.compact) # error: Revealed type: `T::Hash[Symbol, Integer]`

non_nil_values = T.let({"a" => 1}, T::Hash[String, Integer])
T.reveal_type(non_nil_values.compact) # error: Revealed type: `T::Hash[String, Integer]`

nilable_keys = T.let({nil => 1}, T::Hash[T.nilable(Symbol), Integer])
T.reveal_type(nilable_keys.compact) # error: Revealed type: `T::Hash[T.nilable(Symbol), Integer]`

T.reveal_type({a: nil}.compact) # error: Revealed type: `T::Hash[T.untyped, T.untyped]`

class HashWithExtraTypeMember < Hash
  extend T::Generic

  K = type_member { { fixed: Symbol } }
  V = type_member { { fixed: T.nilable(Integer) } }
  Elem = type_member { { fixed: [Symbol, T.nilable(Integer)] } }
  Extra = type_member
end

T.reveal_type(HashWithExtraTypeMember.new.compact) # error: Revealed type: `T::Hash[Symbol, Integer]`
