# typed: true

# Reopens classes that `sealed_reopened__2.rb` defines, before that file is
# read, without restating their ancestors.

module Early
  class IncludesSealed  # error: `Early::Callable` is sealed and cannot be included in `Early::IncludesSealed`
    class Sub < IncludesSealed; end
  end

  class InheritsSealed  # error: `Early::Base` is sealed and cannot be inherited by `Early::InheritsSealed`
    class Sub < InheritsSealed; end
  end
end
