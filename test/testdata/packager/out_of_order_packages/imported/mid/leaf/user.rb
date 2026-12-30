# typed: true

# This package imports `Imported`, whose own file opens `Imported::Mid`.
module Imported::Mid::Leaf::User
  p(Imported::Mid)
end

module Imported
  module Mid
    module Leaf; end
  end
end
