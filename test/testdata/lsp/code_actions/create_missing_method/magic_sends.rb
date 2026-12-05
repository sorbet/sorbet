# typed: true
# selective-apply-code-action: refactor
# enable-experimental-lsp-create-missing-method: true
# assert-no-code-action: refactor
#
# Create missing method is not offered for code that Sorbet desugars to `<Magic>` sends.
#
# Keep this file free of autocorrects. `assert-no-code-action` expects the kinds in sorted order, so it misses a
# refactor action that follows the "Apply all Sorbet fixes" action.

class Opts; end

class Paths
  extend T::Sig

  sig { params(x: Integer).void }
  def takes_kw(x:); end

  sig { returns(Paths) }
  def parent
    self
  end

  sig { params(blk: T.proc.void).void }
  def caller(&blk)
    parent && parent.create_after_and(1)
#                    ^^^^^^^^^^^^^^^^ error: Method `create_after_and` does not exist on `Paths`
#                      ^ apply-code-action: [A] Create missing method
    create_with_splat(*[1, 2])
#   ^^^^^^^^^^^^^^^^^ error: Method `create_with_splat` does not exist on `Paths`
#     ^ apply-code-action: [B] Create missing method
    create_with_block_pass(1, &blk)
#   ^^^^^^^^^^^^^^^^^^^^^^ error: Method `create_with_block_pass` does not exist on `Paths`
#     ^ apply-code-action: [C] Create missing method
    create_with_both(*[1, 2], &blk)
#   ^^^^^^^^^^^^^^^^ error: Method `create_with_both` does not exist on `Paths`
#     ^ apply-code-action: [D] Create missing method
  end

  sig { params(opts: Opts).void }
  def kwsplat(opts)
    takes_kw(**opts)
#            ^^^^^^ error: Method `to_hash` does not exist on `Opts`
#            ^ apply-code-action: [E] Create missing method
  end
end
