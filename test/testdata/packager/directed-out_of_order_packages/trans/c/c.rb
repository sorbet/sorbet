# typed: true

# `Trans::A` also opens `Trans`, and this package imports `Trans::A` through `Trans::B`.
module Trans::C
  p(Trans)
end

module Trans
  module C; end
end
