# frozen_string_literal: true
# typed: strict

class Root::Child < Root::Parent # error: `Root::Child` is a descendant of tracked class or module `Root::Parent` but isn't registered
end
