# typed: strict
# enable-experimental-rbs-comments: true
# enable-experimental-rspec: true

module RSpec
  module Core
    class ExampleGroup
    end
  end
end

class Widget; end

RSpec.describe Widget do
  #: -> Integer
  let(:answer) { 42 }

  #: -> String
  let!(:eager) { "eager" }

  #: -> Widget
  subject { Widget.new }

  #: -> Widget
  subject(:named_subject) { Widget.new }

  #: -> Symbol
  let("string_name") { :name }

  # @overridable
  #: -> Integer
  let(:with_annotation) { 1 }

  #: -> Integer
  let(:with_keyword_splat, **{}) { 1 }

  #: -> Integer
  let(:with_assertion) do
    value = T.unsafe(1) #: as Integer
    T.reveal_type(value) # error: Revealed type: `Integer`
    value
  end

  #: -> Integer
  let(:mismatch) { "not an integer" } # error: Expected `Integer` but found `String("not an integer")` for method result type

  #: (Integer) -> Integer # error: RBS signature has more parameters than in the method definition
  let(:with_param) { 1 }
# ^^^^^^^^^^^^^^^ error: The method `with_param` does not have a `sig`

  it "uses the signatures" do
    T.reveal_type(answer) # error: Revealed type: `Integer`
    T.reveal_type(eager) # error: Revealed type: `String`
    T.reveal_type(subject) # error: Revealed type: `Widget`
    T.reveal_type(named_subject) # error: Revealed type: `Widget`
    T.reveal_type(string_name) # error: Revealed type: `Symbol`
  end

  context "nested" do
    #: -> Integer
    let(:nested) { answer + 1 }

    it "sees both" do
      T.reveal_type(nested) # error: Revealed type: `Integer`
    end
  end

  context "with a positional hash", "key" => "value" do
    #: -> Integer
    let(:after_positional_hash) { 1 }
  end

  context "with a keyword splat", **{focus: true} do
    #: -> Integer
    let(:after_keyword_splat) { 1 }
  end

  shared_examples "shared" do
    #: -> String
    let(:from_shared_examples) { "shared" }
  end

  shared_examples "with empty block parameters" do ||
    #: -> String
    let(:from_empty_block_parameters) { "shared" }
  end
end

RSpec.shared_context "top-level shared context" do
  #: -> Float
  let(:from_shared_context) { 1.0 }

  it "works" do
    T.reveal_type(from_shared_context) # error: Revealed type: `Float`
  end
end

::RSpec.describe "with a root-scoped receiver" do
  #: -> Integer
  let(:root_scoped) { 1 }

  it "works" do
    T.reveal_type(root_scoped) # error: Revealed type: `Integer`
  end
end

RSpec.local_context do
  RSpec.shared_context "inside local context" do
    #: -> Integer
    let(:from_local_context) { 1 }

    it "works" do
      T.reveal_type(from_local_context) # error: Revealed type: `Integer`
    end
  end
end
