# typed: strict

class B::UnregisteredAbstract < A::Parent
  extend T::Helpers

  abstract!
end
