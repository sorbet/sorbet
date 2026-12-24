# typed: true

module RbiMixin # error: `RbiMixin` cannot define behavior, because packages are nested under `RbiMixin`
  include RbiMixin::Helpers
  extend RbiMixin::Helpers
end
