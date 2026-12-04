# typed: true

# `T::Enum` subclasses are abstract, but aren't marked `a`.
class Opus::MixedEnum < T::Enum
  include Opus::Mixin

  enums do
    First = new
  end
end
