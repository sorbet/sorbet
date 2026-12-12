# typed: strict

class Parent
  extend T::Helpers

  track_descendants!
end

class Child < Parent # error: `Child` is a descendant of tracked class or module `Parent` but isn't registered
end
