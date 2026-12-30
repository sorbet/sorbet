# Bison toolchain

Sorbet builds Bison from the GNU release archive, including its bundled gnulib,
with `rules_foreign_cc`. This lets us update Bison independently of the
`rules_bison` dependency that provides the `bison()` rules in `parser/parser/BUILD`.

We patch the C++ skeleton to construct shifted tokens and reduction results directly
in the parser stack. Bison 3.8.2 otherwise pushes an empty symbol and moves the
semantic value into it, which adds work on every push of Sorbet's move-only values.

A second patch reserves the initial 200 stack slots. Bison otherwise constructs
200 empty symbols per parser only to destroy them when `parse()` clears the stack.
Recheck both patches when updating Bison.

To build and inspect the tool directly:

```sh
./bazel build --config=dbg //third_party/bison:bison
bazel-bin/third_party/bison/bison --version
```
