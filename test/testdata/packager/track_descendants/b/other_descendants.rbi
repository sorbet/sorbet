# typed: strict

# Without `--descendants-registry-filename`, registrations may be in any RBI file in the package, split across files.
T::Descendants.register(Root::B::DeepMixin, {Root::B::DeepIncluder => "test/testdata/packager/track_descendants/b/b.rb"})

# Each superclass may still only be registered once per package, even across files.
T::Descendants.register(Root::A::Mixin, {Root::B::Includer => "test/testdata/packager/track_descendants/b/b.rb"}) # error: Descendants of `Root::A::Mixin` have already been registered in this package
