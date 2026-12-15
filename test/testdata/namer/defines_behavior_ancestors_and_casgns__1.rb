# typed: false
# uniquely-defined-behavior: true

# Each class or module here is defined in both files. The definitions in this
# file have no method or call in their body: only a superclass, an `include`
# or `extend`, or a constant assignment that a rewriter turns into a class.
# The definitions in the other file define methods.

class Parent; end
module Mixin; end

class OnlySuperclass < Parent # error: `OnlySuperclass` has behavior defined in multiple files
end

module OnlyInclude # error: `OnlyInclude` has behavior defined in multiple files
  include Mixin
end

module OnlyExtend # error: `OnlyExtend` has behavior defined in multiple files
  extend Mixin
end

class IncludeOnOtherReceiver # error: `IncludeOnOtherReceiver` has behavior defined in multiple files
  Parent.include Mixin
end

StructAssign = Struct.new(:a) # error: `StructAssign` has behavior defined in multiple files

StructAssignWithBlock = Struct.new(:a) do # error: `StructAssignWithBlock` has behavior defined in multiple files
end

DataAssign = Data.define(:a) # error: `DataAssign` has behavior defined in multiple files

ClassNewAssign = Class.new(Parent) # error: `ClassNewAssign` has behavior defined in multiple files
