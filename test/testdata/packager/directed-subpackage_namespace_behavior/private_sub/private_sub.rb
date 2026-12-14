# typed: true

module PrivateSub # error: `PrivateSub` cannot define behavior, because packages are nested under `PrivateSub`
  private_constant :Sub
end
