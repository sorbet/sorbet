# typed: true
# selective-apply-code-action: refactor
# enable-experimental-lsp-create-missing-method: true
# assert-no-code-action: refactor
#
# Create missing method is not offered for `super`, where the stub would be named `<super>`, `<untypedSuper>` or
# `<call-with-block-pass>`.
#
# Keep this file free of autocorrects. `assert-no-code-action` expects the kinds in sorted order, so it misses a
# refactor action that follows the "Apply all Sorbet fixes" action.

class Parent; end

class Child < Parent
  extend T::Sig

  sig { params(x: Integer).void }
  def with_args(x)
    super(x) # error: Method `with_args` does not exist on ancestors of `Child`
#     ^ apply-code-action: [A] Create missing method
  end

  sig { params(x: Integer).void }
  def without_args(x)
    super # error: Method `without_args` does not exist on ancestors of `Child`
#     ^ apply-code-action: [B] Create missing method
  end

  sig { params(x: Integer).void }
  def in_block(x)
    [1].each { super(x) }
#                ^ apply-code-action: [C] Create missing method
  end
end

module Mixin
  extend T::Sig

  sig { params(x: Integer).void }
  def in_module(x)
    super(x)
#     ^ apply-code-action: [D] Create missing method
  end
end
