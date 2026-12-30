# typed: true

# Defines behavior on `Outer`, so this must be its canonical loc (the last one in the symbol table), even though the
# other file is stricter.
class Outer
  def foo; end
end
