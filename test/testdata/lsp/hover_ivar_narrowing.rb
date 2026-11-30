# typed: true

class A
  extend T::Sig

  @@count = T.let(nil, T.nilable(Integer))

  sig { returns(Integer) }
  def self.foo
    @foo ||= T.let(0, T.nilable(Integer))
    T.reveal_type(@foo) # error: `Integer`
    #               ^ hover: Integer
  end

  sig { void }
  def self.bar
    T.reveal_type(@foo) # error: `T.nilable(Integer)`
    #               ^ hover: T.nilable(Integer)
    if @foo.is_a?(Integer)
      T.reveal_type(@foo) # error: `Integer`
      #               ^ hover: Integer
    else
      T.reveal_type(@foo) # error: `NilClass`
      #               ^ hover: NilClass
    end
  end

  sig { void }
  def initialize
    @bar = T.let(nil, T.nilable(String))
  # ^ hover: T.nilable(String)
    T.reveal_type(@bar) # error: `T.nilable(String)`
    #               ^ hover: T.nilable(String)
    @bar = ''
    T.reveal_type(@bar) # error: `String("")`
    #               ^ hover: String("")
  end

  sig { void }
  def baz
    if @@count
      T.reveal_type(@@count) # error: `Integer`
      #                ^ hover: Integer
    end
  end
end
