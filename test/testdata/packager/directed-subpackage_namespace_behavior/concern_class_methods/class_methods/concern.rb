# typed: true

# `class_methods do ... end` becomes a `module ClassMethods` inside the concern, which here is the namespace that
# packages are nested under. (The concern itself is outside this package, so its own `extend` is an error.)
module ConcernClassMethods # error: This file must only define behavior in enclosing package `ConcernClassMethods::ClassMethods`
  extend ActiveSupport::Concern
# ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ error: This file must only define behavior in enclosing package `ConcernClassMethods::ClassMethods`
#        ^^^^^^^^^^^^^ error: Unable to resolve constant `ActiveSupport`
#        ^^^^^^^^^^^^^^^^^^^^^^ error: `extend` may only be used on constants in the package that owns them
  class_methods do
    include Kernel # error: `ConcernClassMethods::ClassMethods` cannot define behavior, because packages are nested under `ConcernClassMethods::ClassMethods`
  end
end
