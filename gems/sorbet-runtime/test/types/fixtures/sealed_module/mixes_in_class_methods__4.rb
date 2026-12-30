module Opus::Types::Test::SealedModuleSandbox
  module SealedElsewhereParent
    extend T::Helpers
    sealed!

    mixes_in_class_methods(ClassMethodsSealedElsewhere)
  end
end
