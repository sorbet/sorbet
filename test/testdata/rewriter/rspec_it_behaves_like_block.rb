# typed: true
# enable-experimental-rspec: true

class RSpec::Core::ExampleGroup
  extend T::Sig
end

RSpec.shared_examples "a collection" do
  it "is a collection" do
  end
end

RSpec.describe Array do
  it_behaves_like "a collection" do
    sig { returns(T::Boolean) }
    let(:empty) { true }

    def helper; end

    it "defines methods from the block in the nested group" do
      T.reveal_type(empty) # error: Revealed type: `T::Boolean`
      helper
    end
  end

  it "does not apply the block's `sig` to the next example" do
    [].length
  end

  it "does not define methods from the block in the outer group" do
    empty # error: Method `empty` does not exist
    helper # error: Method `helper` does not exist
  end
end

RSpec.shared_examples "nested in shared examples" do
  it_behaves_like "a collection" do
    let(:size) { 1 }

    it "can call methods from the block" do
      size
    end
  end
end
