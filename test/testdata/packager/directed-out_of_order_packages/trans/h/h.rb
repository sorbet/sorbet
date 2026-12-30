# typed: true

# `Trans::A` also opens `Trans`. This package imports nothing, but it shares the first stratum with `Trans::A`.
module Trans::H
  p(Trans)
end

module Trans
  module H; end
end
