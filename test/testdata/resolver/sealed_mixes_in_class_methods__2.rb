# typed: true

class IncludesSealedInOtherFile  # error: `SealedWithSealedClassMethods::ClassMethods` is sealed and cannot be extended in `IncludesSealedInOtherFile`
  include SealedWithSealedClassMethods  # error: `SealedWithSealedClassMethods` is sealed and cannot be included in `IncludesSealedInOtherFile`
end
IncludesSealedInOtherFile.class_method

class IncludesUnsealedInOtherFile  # error: `UnsealedWithSealedClassMethods::ClassMethods` is sealed and cannot be extended in `IncludesUnsealedInOtherFile`
  include UnsealedWithSealedClassMethods
end
IncludesUnsealedInOtherFile.class_method

module SealedPassesSealedFromOtherFile
  extend T::Helpers
  sealed!
  mixes_in_class_methods(SealedWithSealedClassMethods::ClassMethods)
end

module UnsealedPassesSealedFromOtherFile
  extend T::Helpers
  mixes_in_class_methods(SealedWithSealedClassMethods::ClassMethods)
end

class IncludesUnsealed
  include HasClassMethods
end
IncludesUnsealed.class_method
