# typed: true

module NotExempt # error: `NotExempt` cannot define behavior, because packages are nested under `NotExempt`
  extend T::Generic
  Elem = type_member
end
