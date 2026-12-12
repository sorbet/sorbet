# frozen_string_literal: true
# typed: true

# Reopens `Root::Child` in a file that comes before `child.rb`. Both files define behavior, so `child.rb`'s loc is
# canonical on the slow path, but editing this file on the fast path re-adds its loc last, so `Root::Child`'s
# canonical loc temporarily points here instead.
class Root::Child
  # Named like `T::Descendants.register`, so that changing it makes the fast path re-resolve `__descendants.rbi`.
  def register; end
end
