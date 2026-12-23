# typed: true

module RbiMixin
  include RbiMixin::Helpers # error: `RbiMixin` cannot have ancestors, because packages are nested under `RbiMixin`
  extend RbiMixin::Helpers # error: `T.class_of(RbiMixin)` cannot have ancestors, because packages are nested under `RbiMixin`
end
