# typed: true

class Foo
  extend T::Sig

  sig { void }
  def bar; end

  sig { void }
  def example
    T.bind(self, T.nilable(Foo))
    # An implicit `self` has an empty loc, so this is left alone.
    bar # error: Method `bar` does not exist on `NilClass` component of `T.nilable(Foo)`
    # This is edited.
    self.bar # error: Method `bar` does not exist on `NilClass` component of `T.nilable(Foo)`
  end
end
