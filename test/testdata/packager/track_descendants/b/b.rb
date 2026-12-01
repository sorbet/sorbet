# typed: strict

module Root::B
  class Child < Root::A::Parent; end

  # Descendants of a tracked class are tracked too, so this must be registered against `Child`.
  class GrandChild < Child; end

  class Includer
    include Root::A::Mixin
  end

  # Descendants of tracked modules are tracked too, through both subclasses and modules.
  class GrandIncluder < Includer; end

  # Includes `Root::A::Mixin` directly, but also through its superclass, so it only needs to be registered against
  # `Includer`.
  class RedundantIncluder < Includer
    include Root::A::Mixin
  end

  # Same, but `Root::A::Mixin` is included further up the superclass chain (by `Includer`, the superclass of
  # `GrandIncluder`), so it only needs to be registered against `GrandIncluder`.
  class DeepRedundantIncluder < GrandIncluder
    include Root::A::Mixin
  end

  # A `T::Enum` that includes a tracked module must itself be registered, but it isn't tracked: its values, which are
  # represented as subclasses of the enum, don't need to be registered.
  class TrackedEnum < T::Enum
    include Root::A::Mixin

    enums do
      First = new
      Second = new
    end
  end

  module SubMixin
    include Root::A::Mixin
  end

  class IndirectIncluder
    include SubMixin
  end

  module DeepMixin
    include SubMixin
  end

  # Includes `Root::A::Mixin` through a chain of modules.
  class DeepIncluder
    include DeepMixin
  end

  # Also includes `Root::A::Mixin` through `SubMixin`, so it only needs to be registered against `SubMixin`.
  class BothIncluder
    include Root::A::Mixin
    include SubMixin
  end

  class Unregistered < Root::A::Parent; end
# ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ error: `Root::B::Unregistered` is a descendant of tracked class or module `Root::A::Parent` but isn't registered

  # Registered, but against the wrong superclass.
  class WrongSuperclass < Child; end
# ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ error: `Root::B::WrongSuperclass` is a descendant of tracked class or module `Root::B::Child` but isn't registered

  # Abstract descendants must be registered with `:abstract`.
  class AbstractChild < Root::A::Parent
    extend T::Helpers
    abstract!
  end

  # So must abstract modules (which includes interfaces).
  module InterfaceMixin
    extend T::Helpers
    interface!
    include Root::A::Mixin
  end

  # Not a descendant of a tracked class, so it doesn't need to be registered.
  class Plain < Root::A::Untracked; end
end

T::Descendants.register(Root::A::Untracked, :class, {Root::B::Plain => "test/testdata/packager/track_descendants/b/b.rb"}) # error: `register` can only be called in a file named `__descendants.rbi`
