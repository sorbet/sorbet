# error: unpackaged.rb` does not belong to a package
# typed: true

# The prelude package `Prelude` also defines `PreludeRoot`.
p(PreludeRoot) # error: `PreludeRoot` referenced before it is defined

class PreludeRoot; end
