# typed: true
# selective-apply-code-action: refactor.extract
# enable-experimental-lsp-extract-to-variable: true

a = T.let(1, T.nilable(Integer))

puts(a&.to_s)
puts(a&.to_s)
#    ^ apply-code-action: [A] Extract Variable (this occurrence only)
#    ^ apply-code-action: [B] Extract Variable (all 2 occurrences)

b = T.unsafe(1)

  1.times do b&.foo end
# ^^^^^^^^^^^^^^^^^^^^^ apply-code-action: [C] Extract Variable (this occurrence only)
  c = T.unsafe(1)
  c.to_s
  c&.foo
  c&.to_s
  c&.to_s
# ^^^^^^^ apply-code-action: [D] Extract Variable (this occurrence only)
# ^^^^^^^ apply-code-action: [E] Extract Variable (all 2 occurrences)

class A
  attr_accessor :value
end

object = T.let(A.new, T.nilable(A))
object&.value ||= [1]
#                 ^^^ apply-code-action: [F] Extract Variable (this occurrence only)
#                 ^^^ apply-code-action: [G] Extract Variable (all 2 occurrences)
object&.value ||= [1]
