# typed: true

module RbiSingleton # error: `RbiSingleton` cannot define behavior, because packages are nested under `RbiSingleton`
  class << self
    sig { returns(Integer) }
    def helper; end
  end
end
