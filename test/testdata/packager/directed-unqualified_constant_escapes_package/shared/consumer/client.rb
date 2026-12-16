# typed: true
# stratum: 0

module Shared # error: Package `Shared::Consumer` may not open `Shared`
  module Consumer
    class Client
      def call
        # `Secret` is defined in the parent package `Shared`, which this package doesn't import. This file nests
        # `module Shared` around `module Consumer`, so `Shared` is a lexical scope here, but constant resolution
        # skips the members of a package that the file can't reference, as if the file had used the compact form
        # `module Shared::Consumer`. Otherwise, whether `Secret` resolved would depend on whether `Shared`'s files
        # had been read, which package-directed mode doesn't guarantee.
        Secret
      # ^^^^^^ error: Unable to resolve constant `Secret`

        # The same goes for `Secret2`.
        Secret2
      # ^^^^^^^ error: Unable to resolve constant `Secret2`
      end
    end
  end
end
