# typed: false

class OnlyTests
  it "also works" do; end
end

class OnlyDescribe
  describe "also nested" do; end
end

module OnlyModuleFunction
  module_function
end

class EmptyStruct < T::Struct
end

class DescribeOnlyIt
  describe "with it" do
    it "also works" do; end
  end
end

class DescribeOnlyLet
  describe "with let" do
    let(:y) { 2 }
  end
end

module ConstAndNested
  A2 = 2
  module Inner2; end
end

module ConstAndCall
  B2 = 2
  puts
end
