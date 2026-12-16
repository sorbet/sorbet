# typed: false

module Outer
  class IncludesSealedLaxReopen
    class Sub < IncludesSealedLaxReopen; end
  end

  class InheritsSealedLaxReopen
    class Sub < InheritsSealedLaxReopen; end
  end
end
