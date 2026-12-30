# typed: true
extend T::Sig

class Pair
  extend T::Generic
  Key = type_member
  Value = type_member(:out)
end

sig do
  type_parameters(:U)
    .params(x: T.any(Pair[Integer, T.type_parameter(:U)], Pair[String, Symbol]))
    .returns(T.type_parameter(:U))
end
def union_bound(x)
  T.unsafe(nil)
end

# We currently do eager type constraint satisfaction on argument types, so `U` is
# constrained to `Symbol` even though `Integer` doesn't match the `String` value
# for `Key`.
T.reveal_type(union_bound(Pair[String, Symbol].new)) # error: Revealed type: `Symbol`
