# typed: true

module RbiBehavior # error: `RbiBehavior` cannot define behavior, because packages are nested under `RbiBehavior`
  sig { returns(Integer) }
  def self.helper; end
end
