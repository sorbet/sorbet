# typed: false
# uniquely-defined-behavior: true

# Each class or module here is defined in both files, with bodies that Sorbet's
# rewriters change, so whether it has behavior in more than one file depends on
# whether its body counts as defining behavior.

# Only `it` blocks, which the Minitest rewriter turns into methods.
class OnlyTests # error: `OnlyTests` has behavior defined in multiple files
  it "works" do; end
end

# Only `describe`, which the Minitest rewriter turns into a nested class.
class OnlyDescribe # error: `OnlyDescribe` has behavior defined in multiple files
  describe "nested" do; end
end

# Only `module_function`, which the rewriter removes.
module OnlyModuleFunction # error: `OnlyModuleFunction` has behavior defined in multiple files
  module_function
end

# Nothing written in the body; the `T::Struct` rewriter adds `initialize`.
class EmptyStruct < T::Struct # error: `EmptyStruct` has behavior defined in multiple files
end

# `describe` blocks containing only `it`, or only `let`. The Minitest rewriter
# turns each into a nested class, which never counts as defining behavior: the
# `describe` call counts toward the enclosing class instead.
class DescribeOnlyIt # error: `DescribeOnlyIt` has behavior defined in multiple files
  describe "with it" do
    it "works" do; end
  end
end

class DescribeOnlyLet # error: `DescribeOnlyLet` has behavior defined in multiple files
  describe "with let" do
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
