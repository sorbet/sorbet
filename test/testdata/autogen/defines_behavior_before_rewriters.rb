# typed: true
# Definitions whose bodies Sorbet's rewriters change.

class OnlyTests
  it "works" do; end
end

class OnlyDescribe
  describe "nested" do; end
end

module OnlyModuleFunction
  module_function
end

class EmptyStruct < T::Struct
end

module Outer
  D = Data.define(:a)
  S = Struct.new(:a)
end

# Methods written inside the block passed to `Struct.new` or `Data.define`
# belong to that class, not to the module the constant is in.
module StructWithBlock
  X = Struct.new(:a) do
    def m; end
  end
end

module DataWithBlock
  Y = Data.define(:a) do
    def m; end
  end
end

# Several statements: a constant and a nested module, then a constant and a call.
module ConstAndNested
  A = 1
  module Inner; end
end

module ConstAndCall
  A = 1
  puts
end
