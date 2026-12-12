# typed: true

module Outer
  class IncludesSealed
    include Callable
  end

  class IncludedElsewhere
    include Callable
  end
end
