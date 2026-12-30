# typed: true

module Root # error: `Root` cannot define behavior, because packages are nested under `Root`
  extend T::Generic

  Elem = type_member
end
