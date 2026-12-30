# typed: true

module SealedWithSealedClassMethods
  extend T::Helpers
  sealed!

  module ClassMethods
    extend T::Helpers
    sealed!

    def class_method; end
  end

  mixes_in_class_methods(ClassMethods)
end

class IncludesSealedInSealedFile
  include SealedWithSealedClassMethods
end
IncludesSealedInSealedFile.class_method

module SealedWithUnsealedClassMethods
  extend T::Helpers
  sealed!

  module ClassMethods
    def class_method; end
  end

  mixes_in_class_methods(ClassMethods)
end

class IncludesSealedWithUnsealedClassMethods
  include SealedWithUnsealedClassMethods
end
IncludesSealedWithUnsealedClassMethods.class_method

module UnsealedWithSealedClassMethods
  extend T::Helpers

  module ClassMethods
    extend T::Helpers
    sealed!

    def class_method; end
  end

  mixes_in_class_methods(ClassMethods)  # error: `UnsealedWithSealedClassMethods::ClassMethods` is sealed, so `UnsealedWithSealedClassMethods` must be sealed in the same file to pass it to `mixes_in_class_methods`
end

class IncludesUnsealedInSealedFile
  include UnsealedWithSealedClassMethods
end
IncludesUnsealedInSealedFile.class_method

module HasClassMethods
  extend T::Helpers

  module ClassMethods
    def class_method; end
  end

  mixes_in_class_methods(ClassMethods)
end
