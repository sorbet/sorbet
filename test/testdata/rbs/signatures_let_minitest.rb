# typed: true
# enable-experimental-rbs-comments: true

# Minitest's `describe` blocks are rewritten without `--enable-experimental-rspec`, but `RSpec.describe` blocks are not.

module Minitest; end
class Minitest::Test; end
class Minitest::Spec < Minitest::Test
  def self.let(name, &blk); end
end

module RSpec
  def self.describe(*args, &blk); end
end

class WidgetTest < Minitest::Spec
  describe "widget" do
    #: -> Integer
    let(:answer) { 42 }

    it "uses the signature" do
      T.reveal_type(answer) # error: Revealed type: `Integer`
    end
  end
end

RSpec.describe "without the RSpec flag" do
  #: -> Integer # error: Unused RBS signature comment. No method definition found after it
  let(:answer) { 42 }
# ^^^ error: Method `let` does not exist on `T.class_of(<root>)`
end
