# typed: true
def test_large_int
  [
    0B, # error: numeric literal without digits
    0X, # error: numeric literal without digits
    00,
    9223372036854775807,
    -9223372036854775808,
    18446744073709551616, # error: Unsupported integer
    0xcafe,
    0755,
    -0755,
    07_55,
    0x100000000,
    -0b100000000000000000000000000000000,
    0x7fffffffffffffff,
    0x8000000000000000,
    0x10000000000000001,
    0_0,
    1_, # error: trailing `_`
  ]
end
