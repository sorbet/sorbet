module Opus::Types::Test::SealedModuleSandbox
  module Parent
    extend T::Helpers
    sealed!

    module ClassMethods
      extend T::Helpers
      sealed!
    end

    mixes_in_class_methods(ClassMethods)
  end

  class ChildGood1
    include Parent
  end
end
