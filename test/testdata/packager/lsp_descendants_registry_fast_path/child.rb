# frozen_string_literal: true
# typed: true

class Root::Child < Root::Parent
  # Defines behavior, so that this loc (which comes after `a_reopen.rb`'s) is canonical on the slow path.
  def child; end
end
