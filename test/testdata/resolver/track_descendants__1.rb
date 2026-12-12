# typed: true

class Parent
  extend T::Helpers
  track_descendants!
end

module Mixin
  extend T::Helpers
  track_descendants!
end

class Child < Parent; end

class OtherChild < Parent; end

class MixinChild
  include Mixin
end

class Unregistered < Parent; end # error: `Unregistered` is a descendant of tracked class or module `Parent` but isn't registered

# Calls outside of RBI files are rejected.
T::Descendants.register(Mixin, {MixinChild => "test/testdata/resolver/track_descendants__1.rb"}) # error: `register` can only be called in an RBI file
