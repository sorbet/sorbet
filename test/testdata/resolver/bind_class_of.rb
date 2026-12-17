# typed: true

class Test
  extend T::Sig

  sig {params(blk: T.proc.bind(T.class_of(Test)).void).void}
  def self.test(&blk)
  end
end

Test.test do
  T.reveal_type(self) # error: Revealed type: `T.class_of(Test)`
end

class FixedTemplate
  extend T::Sig
  extend T::Generic

  Elem = type_template { {fixed: Integer} }

  sig {params(blk: T.proc.bind(T.class_of(FixedTemplate)).void).void}
  def self.test(&blk)
  end
end

FixedTemplate.test do
  T.reveal_type(self) # error: Revealed type: `T.class_of(FixedTemplate)`
end

class UnfixedTemplate
  extend T::Sig
  extend T::Generic

  Elem = type_template

  sig {params(blk: T.proc.bind(T.class_of(UnfixedTemplate)).void).void} # error: Malformed `bind`: Can only bind to simple class names
  def self.test(&blk)
  end
end
