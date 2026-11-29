# frozen_string_literal: true
# typed: strict

class Root::Child < Root::Parent # error: add `Root::Child => "test/testdata/packager/lsp_update_descendants_registry/child.rb"` to T::Descendants.register(Root::Parent, ...) in `__descendants.rbi` in this package
end
