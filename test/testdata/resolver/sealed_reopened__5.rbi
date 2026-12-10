# typed: true

module Outer
  class IncludesSealed
    include Callable  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludesSealed`
  end

  class IncludedElsewhere
    include Callable  # error: `Outer::Callable` is sealed and cannot be included in `Outer::IncludedElsewhere`
  end
end
