# typed: true

module MidBad
  module Inner # error: `MidBad::Inner` cannot define behavior, because packages are nested under `MidBad::Inner`
    extend T::Generic
    Elem = type_member
  end
end
