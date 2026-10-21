# typed: true

module PrivateSub::Sub
  class Thing; end

  PrivateSub::Sub::Thing # error: Non-private reference to private constant `PrivateSub::Sub` referenced
end

PrivateSub::Sub::Thing # error: Non-private reference to private constant `PrivateSub::Sub` referenced
