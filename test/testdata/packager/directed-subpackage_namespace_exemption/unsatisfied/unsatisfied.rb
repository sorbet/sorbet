# typed: true

module Unsatisfied # error: `Unsatisfied` can only define behavior if every package nested under `Unsatisfied` imports it
  extend T::Generic
  Elem = type_member
end
