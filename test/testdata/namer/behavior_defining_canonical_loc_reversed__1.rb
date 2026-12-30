# typed: true

# Defines behavior on `Outer`, so this must be its canonical loc (the last one in the symbol table), even though the
# other file is stricter and comes after this one.
class Outer
  def foo; end
end
