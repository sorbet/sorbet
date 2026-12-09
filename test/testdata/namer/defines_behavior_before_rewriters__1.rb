# typed: false
# uniquely-defined-behavior: true

# Each class or module here is defined in both files, with bodies that Sorbet's
# rewriters change, so whether it has behavior in more than one file depends on
# whether its body counts as defining behavior.

# Only `it` blocks, which the Minitest rewriter turns into methods.
class OnlyTests
  it "works" do; end
end

# Only `describe`, which the Minitest rewriter turns into a nested class.
class OnlyDescribe
  describe "nested" do; end
end

# Only `module_function`, which the rewriter removes.
module OnlyModuleFunction
  module_function
end

# Nothing written in the body; the `T::Struct` rewriter adds `initialize`.
class EmptyStruct < T::Struct # error: `EmptyStruct` has behavior defined in multiple files
end

# `describe` blocks containing only `it`, or only `let`. The Minitest rewriter
# turns each into a nested class.
class DescribeOnlyIt
  describe "with it" do
    it "works" do; end
  end
end

class DescribeOnlyLet
  describe "with let" do # error: `DescribeOnlyLet::<describe 'with let'>` has behavior defined in multiple files
    let(:x) { 1 }
  end
end

# Several statements: a constant and a nested module, then a constant and a call.
module ConstAndNested
  A1 = 1
  module Inner1; end
end

module ConstAndCall # error: `ConstAndCall` has behavior defined in multiple files
  B1 = 1
  puts
end
