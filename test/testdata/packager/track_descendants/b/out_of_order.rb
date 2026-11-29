# typed: strict

# Descendants of tracked classes must be tracked regardless of the order in which they're defined. Here, each class is
# defined before its superclass.
module Root::B
  class OutOfOrderGrandChild < OutOfOrderChild; end
# ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ error: `Root::B::OutOfOrderGrandChild` is a descendant of tracked class or module `Root::B::OutOfOrderChild` but isn't registered

  class OutOfOrderChild < OutOfOrderParent; end

  class OutOfOrderParent < Root::A::Parent; end

  # Same, but through modules.
  class OutOfOrderIncluder
# ^^^^^^^^^^^^^^^^^^^^^^^^ error: `Root::B::OutOfOrderIncluder` is a descendant of tracked class or module `Root::B::OutOfOrderDeepMixin` but isn't registered
    include OutOfOrderDeepMixin
  end

  module OutOfOrderDeepMixin
    include OutOfOrderSubMixin
  end

  module OutOfOrderSubMixin
    include Root::A::Mixin
  end
end
