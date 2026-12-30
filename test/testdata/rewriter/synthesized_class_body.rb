# typed: true

S = Struct.new(:a) do
  attr_reader :from_struct
end
S.new(1).from_struct

D = Data.define(:a) do
  attr_reader :from_data
end
D.new(a: 1).from_data

C = Class.new do
  attr_reader :from_class_new
end
C.new.from_class_new

class Outer
  Nested = Struct.new(:a) do
    attr_reader :from_nested_struct
  end
end
Outer::Nested.new(1).from_nested_struct
