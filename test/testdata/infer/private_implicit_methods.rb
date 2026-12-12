# typed: true

class A
  def initialize_copy(other)
    1
  end

  def initialize_dup(other)
    1
  end

  def initialize_clone(other)
    1
  end

  def respond_to_missing?(name, include_private)
    false
  end
end

a = A.new
a.initialize_copy(a) # error: Non-private call to private method `initialize_copy`
a.initialize_dup(a) # error: Non-private call to private method `initialize_dup`
a.initialize_clone(a) # error: Non-private call to private method `initialize_clone`
a.respond_to_missing?(:foo, false) # error: Non-private call to private method `respond_to_missing?`

class B
  def self.initialize_copy(other)
    1
  end
end

B.initialize_copy(B.new)
