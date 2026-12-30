# typed: true
# enable-suggest-unsafe: true

class Example
  extend T::Sig

  sig { params(other: Example, maybe_other: T.nilable(Example)).void }
  def example(other, maybe_other)
    # An implicit `self` and the receiver of `&.` have empty locs, so these are left alone.
    missing(1) # error: Method `missing` does not exist on `Example`
    maybe_other&.missing(1) # error: Method `missing` does not exist on `Example`
    # This is edited.
    other.missing(1) # error: Method `missing` does not exist on `Example`
  end
end
