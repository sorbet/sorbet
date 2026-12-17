# typed: true
# selective-apply-code-action: refactor.extract

class A
  extend T::Sig

  sig { params(xs: Integer, blk: T.nilable(T.proc.void)).returns(Integer) }
  def self.takes(*xs, &blk)
         # | apply-code-action: [A] Move method to a new module
    xs.size
  end

  sig { returns(Integer) }
  def self.implicit_self
    # An implicit `self` has an empty receiver loc, so this call is left alone.
    takes(1)
  end
end

class B
  extend T::Sig

  sig { returns(T.class_of(A)) }
  def a
    A
  end

  sig { returns(T.nilable(T.class_of(A))) }
  def maybe_a
    A
  end

  sig { params(blk: T.proc.void).void }
  def example(&blk)
    # This is edited.
    A.takes(1)
    # These receiver locs are empty or are those of a `<Magic>` receiver, so these calls are left alone.
    A.takes(*[1, 2])
    A.takes(&blk)
    A.takes(*[1, 2], &blk)
    a && a.takes(1)
    maybe_a&.takes(1)
  end
end
