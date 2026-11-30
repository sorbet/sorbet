# typed: false
# selective-apply-code-action: refactor.extract
# enable-experimental-lsp-extract-to-variable: true
# assert-no-code-action: refactor.extract

object[*indices] ||= rhs
#      ^^^^^^^^ apply-code-action: [A] Extract Variable (this occurrence only)
object[index, *indices] &&= rhs
#             ^^^^^^^^ apply-code-action: [B] Extract Variable (this occurrence only)
object[key: value] += rhs
#      ^^^^^^^^^^ apply-code-action: [C] Extract Variable (this occurrence only)
object[index, key: value] ||= rhs
#             ^^^^^^^^^^ apply-code-action: [D] Extract Variable (this occurrence only)
object[**kwargs] &&= rhs
#      ^^^^^^^^ apply-code-action: [E] Extract Variable (this occurrence only)
object[key: value, **kwargs] += rhs
#                  ^^^^^^^^ apply-code-action: [F] Extract Variable (this occurrence only)
