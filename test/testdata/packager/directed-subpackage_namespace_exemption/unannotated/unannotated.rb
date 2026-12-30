# typed: true

module Unannotated # error: `Unannotated` cannot define behavior, because packages are nested under `Unannotated`
  extend T::Generic
  Elem = type_member
end
