# typed: strict

# Not the configured registry file, so this registration is rejected.
T::Descendants.register(Parent, {OtherChild => "lib/other_child.rb"})
