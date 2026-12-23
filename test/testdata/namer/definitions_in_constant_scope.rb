# typed: true

# Ruby runs these definitions while it evaluates the constant reference's scope, so Sorbet enters
# them too, even though the reference itself is unsupported.

  (class A; X = 1; def m; end; end)::B
#           ^ error: Unable to resolve constant `X`
# ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ error: Dynamic constant references are unsupported

  (def foo; end)::C
# ^^^^^^^^^^^^^^^^^ error: Dynamic constant references are unsupported
