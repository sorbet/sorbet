# typed: true
# enable-experimental-rbs-comments: true
# enable-experimental-rspec: true

# The Minitest rewriter only turns `let` and `subject` into methods directly inside a `describe` block. Anywhere else a
# signature comment stays unused, instead of attaching to the next method definition.

module RSpec
  def self.local_context(&blk); end
  def self.shared_context(name, &blk); end

  module Core
    class ExampleGroup
      def self.let(name, &blk); end
      def self.subject!(name = nil, &blk); end
      def self.context(name, &blk); end
      def self.describe(*args, &blk); end
    end
  end
end

class Base
  def self.let(name, &blk); end
  def self.context(name, &blk); end
  def self.helpers(&blk); end
end

class OutsideDescribe < Base
  #: -> Integer # error: Unused RBS signature comment. No method definition found after it
  let(:at_class_level) { 1 }

  def helper
    "not an integer"
  end

  helpers do
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:in_other_block) { 1 }
  end

  context "without an enclosing describe" do
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:in_context) { 1 }
  end

  # This block has no example groups to rewrite, so the rewriter leaves it alone.
  RSpec.local_context do
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:in_local_context) { 1 }

    RSpec.local_context do
      RSpec.shared_context "inside a nested local context" do
        #: -> Integer # error: Unused RBS signature comment. No method definition found after it
        let(:in_nested_local_context) { 1 }
      end
    end
  end
end

RSpec.describe "statements that are not rewritten" do
  if T.unsafe(true)
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:in_if) { 1 }
  end

  [1, 2].each do |n|
    context "context #{n}" do
      #: -> Integer # error: Unused RBS signature comment. No method definition found after it
      let(:in_loop) { n }
    end
  end

  name = :dynamic
  #: -> Integer # error: Unused RBS signature comment. No method definition found after it
  let(name) { 1 }

  blk = proc { 1 }
  #: -> Integer # error: Unused RBS signature comment. No method definition found after it
  let(:block_pass, &blk)

  #: -> Integer # error: Unused RBS signature comment. No method definition found after it
  subject! { 1 }

  # Nested inside an RSpec `describe`, a `describe` needs a description.
  describe do
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:in_describe_without_description) { 1 }
  end

  descriptions = ["splat"]
  describe(*descriptions) do
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:in_splatted_describe) { 1 }
  end

  shared_examples "with block parameters" do |arg|
    #: -> Integer # error: Unused RBS signature comment. No method definition found after it
    let(:from_param) { arg }
  end
end
