# typed: true

# Reopens classes that `sealed_reopened__2.rb` defines, before that file is
# read, without restating their ancestors.

module Early
  class IncludesSealed
    class Sub < IncludesSealed; end
  end

  class InheritsSealed
    class Sub < InheritsSealed; end
  end
end
