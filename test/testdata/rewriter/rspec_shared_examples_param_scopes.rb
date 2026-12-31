# typed: true
# enable-experimental-rspec: true
# enable-experimental-requires-ancestor: true

module RSpec
  module Core
    class ExampleGroup
      def self.test_each(arg, &blk); end
      def expect(arg); end
      def eq(arg); end
    end
  end
end

# Block params of `shared_examples` are visible in every scope synthesized from its body, except
# where a method's own param shadows them.

class MyTest < RSpec::Core::ExampleGroup
  describe "shared examples params" do
    shared_examples "table" do |name, rows|
      T.reveal_type(name) # error: `T.untyped`

      test_each(rows) do |row|
        it "checks #{name}", :aggregate_failures do
          expect(row).to eq(name)
        end
      end

      context "when nested" do
        let(:value) { name }

        it "reads params from a nested group" do
          T.reveal_type(rows) # error: `T.untyped`
        end
      end

      T::Sig::WithoutRuntime.sig { params(name: Integer).void }
      def typed_helper(name)
        T.reveal_type(name) # error: `Integer`
      end
    end
  end
end

# A bare `shared_examples` and the groups nested in it can use the enclosing group's `let`s.

RSpec.describe "outer group" do
  let(:outer_value) { 1 }

  shared_examples "uses the outer group" do
    let(:doubled) { outer_value * 2 }

    context "when nested" do
      it "sees the outer group" do
        T.reveal_type(outer_value) # error: `T.untyped`
      end
    end
  end

  describe "includer" do
    include_examples "uses the outer group"
  end
end
