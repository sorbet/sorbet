# typed: strict

# Not the configured registry file, so this registration is rejected.
T::Descendants.register(A::Parent, :class, {B::OtherChild => "b/other_child.rb"})
