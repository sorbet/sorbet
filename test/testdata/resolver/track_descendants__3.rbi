# typed: true

# Registrations may be spread across RBI files, but each superclass's descendants must be registered in one call.
T::Descendants.register(Mixin, {MixinChild => "test/testdata/resolver/track_descendants__1.rb"})

T::Descendants.register(Parent, {Child => "test/testdata/resolver/track_descendants__1.rb"}) # error: Descendants of `Parent` have already been registered

