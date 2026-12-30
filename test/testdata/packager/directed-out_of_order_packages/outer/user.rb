# typed: true

# `Outer::Mid::Leaf` opens `Outer::Mid` too, but `Outer` doesn't import it.
module Outer::User
  p(Outer::Mid) # error: `Outer::Mid` referenced before it is defined
end

module Outer::Mid; end
