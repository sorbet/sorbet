# typed: true
# uniquely-defined-behavior: true

# RBI files are never loaded, so their behavior doesn't conflict with the
# behavior in the file that defines the constant, and doesn't make the RBI
# the canonical loc (the last one in the symbol table).
module DefinedInRbAndRbi
  def from_rb; end
end
