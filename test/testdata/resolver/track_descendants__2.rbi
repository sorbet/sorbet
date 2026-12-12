# typed: true

T::Descendants.register(
  Parent,
  {
    Child => "test/testdata/resolver/track_descendants__1.rb",
    OtherChild => "test/testdata/resolver/track_descendants__1.rb",
  },
)
