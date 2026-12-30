# typed: true

module Outer
  class IncludedElsewhereReopened
    def baz; end
  end

  class InheritsElsewhereReopened
    def baz; end
  end
end
