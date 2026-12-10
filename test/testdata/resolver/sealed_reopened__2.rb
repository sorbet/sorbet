# typed: true

module Outer
  module Callable
    extend T::Helpers
    sealed!
  end

  class Base
    extend T::Helpers
    sealed!
  end

  # Reopened in a file with the same strictness level
  class IncludesSealed
    include Callable  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludesSealed`
    def foo; end
  end

  class InheritsSealed < Base  # error: `Outer::Base` is sealed and cannot be inherited by `Outer::InheritsSealed`
    def foo; end
  end

  # Reopened in a less strict file
  class IncludesSealedLaxReopen
    include Callable
    def foo; end
  end

  class InheritsSealedLaxReopen < Base
    def foo; end
  end

  # Defined here, and reopened elsewhere to include a sealed module
  class IncludedElsewhere  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludedElsewhere`
    def foo; end
  end
end

module Early
  module Callable
    extend T::Helpers
    sealed!
  end

  class Base
    extend T::Helpers
    sealed!
  end

  class IncludesSealed
    include Callable  # error: `Early::Callable` is sealed and cannot be included in `Early::IncludesSealed`
    def foo; end
  end

  class InheritsSealed < Base  # error: `Early::Base` is sealed and cannot be inherited by `Early::InheritsSealed`
    def foo; end
  end
end

module Outer
  # Defined here, included in another file, and reopened in a third
  class IncludedElsewhereReopened
    def foo; end
  end

  class InheritsElsewhereReopened
    def foo; end
  end

  # Inherits here, and restates the superclass in another file
  class RestatesSealedSuperclass < Base  # error: `Outer::Base` is sealed and cannot be inherited by `Outer::RestatesSealedSuperclass`
    def foo; end
  end

  module HasSealedClassMethods
    extend T::Helpers
    sealed!

    module ClassMethods
      extend T::Helpers
      sealed!
    end

    mixes_in_class_methods(ClassMethods)
  end

  class MixesInSealedClassMethods
    include HasSealedClassMethods
  end
end

module Outer
  # Included or inherited here, and defined in another file
  class IncludesInSealedFileOnly
    include Callable
  end

  class InheritsInSealedFileOnly < Base
  end
end
