# typed: true

module Outer
  class IncludesSealed  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludesSealed`
    class Sub < IncludesSealed; end
  end

  class InheritsSealed  # error: `Outer::Base` is sealed and cannot be inherited by `Outer::InheritsSealed`
    class Sub < InheritsSealed; end
  end

  class IncludesFromOtherFile
    include Callable  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludesFromOtherFile`
  end

  class InheritsFromOtherFile < Base  # error: `Outer::Base` is sealed and cannot be inherited by `Outer::InheritsFromOtherFile`
  end

  class IncludedElsewhere
    include Callable  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludedElsewhere`
  end
end

module Outer
  class IncludedElsewhereReopened
    include Callable
    def bar; end
  end

  class InheritsElsewhereReopened < Base
    def bar; end
  end

  class RestatesSealedSuperclass < Base  # error: `Outer::Base` is sealed and cannot be inherited by `Outer::RestatesSealedSuperclass`
  end

  class MixesInSealedClassMethodsElsewhere  # error: `Outer::HasSealedClassMethods::ClassMethods` is sealed and cannot be extended in `Outer::MixesInSealedClassMethodsElsewhere`
    include HasSealedClassMethods  # error: `Outer::HasSealedClassMethods` is sealed and cannot be included in `Outer::MixesInSealedClassMethodsElsewhere`
  end
end

module Outer
  class IncludesInSealedFileOnly
    def foo; end
  end

  class InheritsInSealedFileOnly
    def foo; end
  end
end
