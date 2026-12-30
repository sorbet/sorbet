load("@bazel_tools//tools/build_defs/repo:http.bzl", "http_archive")

# We define our externals here instead of directly in WORKSPACE
def register_sorbet_dependencies():
    http_archive(
        name = "platforms",
        url = "https://github.com/bazelbuild/platforms/releases/download/0.0.10/platforms-0.0.10.tar.gz",
        sha256 = "218efe8ee736d26a3572663b374a253c012b716d8af0c07e842e82f238a0a7ee",
    )

    http_archive(
        name = "prism",
        url = "https://github.com/ruby/prism/releases/download/v2.2.0/libprism-src.tar.gz",
        sha256 = "90ca78764859d84cf9df0bf6efcbf5fc0778832497cfaa713c8d0d7dc29e95bf",
        build_file = "@com_stripe_ruby_typer//third_party:prism.BUILD",
        strip_prefix = "libprism-src",
    )

    http_archive(
        name = "doctest",
        url = "https://github.com/doctest/doctest/archive/v2.4.9.zip",
        sha256 = "88a552f832ef3e4e7b733f9ab4eff5d73d7c37e75bebfef4a3339bf52713350d",
        strip_prefix = "doctest-2.4.9",
    )

    http_archive(
        name = "dtl",
        url = "https://github.com/cubicdaiya/dtl/archive/v1.21.tar.gz",
        sha256 = "90ed2dbf4e6d687737fe25f118bbcb6aed778cecc3f2115d191a032bf8643dbd",
        build_file = "@com_stripe_ruby_typer//third_party:dtl.BUILD",
        strip_prefix = "dtl-1.21",
    )

    http_archive(
        name = "yaml_cpp",
        url = "https://github.com/jbeder/yaml-cpp/archive/yaml-cpp-0.6.3.zip",
        sha256 = "7c0ddc08a99655508ae110ba48726c67e4a10b290c214aed866ce4bbcbe3e84c",
        build_file = "@com_stripe_ruby_typer//third_party:yaml_cpp.BUILD",
        strip_prefix = "yaml-cpp-yaml-cpp-0.6.3",
    )

    http_archive(
        name = "spdlog",
        url = "https://github.com/gabime/spdlog/archive/refs/tags/v1.16.0.tar.gz",
        sha256 = "8741753e488a78dd0d0024c980e1fb5b5c85888447e309d9cb9d949bdb52aa3e",
        build_file = "@com_stripe_ruby_typer//third_party:spdlog.BUILD",
        strip_prefix = "spdlog-1.16.0",
    )

    # We don't use this directly, but protobuf will skip defining its own
    # `@zlib` if it's present.
    http_archive(
        name = "zlib",
        url = "https://github.com/madler/zlib/archive/v1.3.1.zip",
        build_file = "@com_stripe_ruby_typer//third_party:zlib.BUILD",
        sha256 = "50b24b47bf19e1f35d2a21ff36d2a366638cdf958219a66f30ce0861201760e6",
        strip_prefix = "zlib-1.3.1",
    )

    # proto_library, cc_proto_library, and java_proto_library rules implicitly
    # depend on @com_google_protobuf for protoc and proto runtimes.
    # This statement defines the @com_google_protobuf repo.
    http_archive(
        name = "com_google_protobuf",
        url = "https://github.com/protocolbuffers/protobuf/archive/v3.27.0.zip",
        sha256 = "913530eba097b17f58b9087fe9c4944de87b56913e3e340b91e317d1e6763dde",
        strip_prefix = "protobuf-3.27.0",
        patches = [
            "@com_stripe_ruby_typer//third_party:com_google_protobuf/cpp_opts.bzl.patch",
        ],
    )

    http_archive(
        name = "libprotobuf-mutator",
        url = "https://github.com/google/libprotobuf-mutator/archive/68e10c13248517c5bcd531d0e02be483da83fc13.zip",
        sha256 = "8684276b996e8d8541ed3703420f9dbcc17702bd7b13c6f3d9c13a4656597c76",
        build_file = "@com_stripe_ruby_typer//third_party:libprotobuf-mutator.BUILD",
        strip_prefix = "libprotobuf-mutator-68e10c13248517c5bcd531d0e02be483da83fc13",
    )

    http_archive(
        name = "lmdb",
        url = "https://github.com/LMDB/lmdb/archive/da9aeda08c3ff710a0d47d61a079f5a905b0a10a.zip",
        sha256 = "893a324b60c6465edcf7feb7dafacb3d5f5803649f1b5de6f453b3a6d9e2bb97",
        build_file = "@com_stripe_ruby_typer//third_party:lmdb.BUILD",
        strip_prefix = "lmdb-da9aeda08c3ff710a0d47d61a079f5a905b0a10a",
        patches = [
            "@com_stripe_ruby_typer//third_party:lmdb/strdup.patch",
        ],
    )

    http_archive(
        name = "rapidjson",
        url = "https://github.com/Tencent/rapidjson/archive/f376690822cbc2d17044e626be5df21f7d91ca8f.zip",
        sha256 = "9425276583dff9020cee6332472b0cf247ae325cb5f26dbe157183f747da3910",
        build_file = "@com_stripe_ruby_typer//third_party:rapidjson.BUILD",
        strip_prefix = "rapidjson-f376690822cbc2d17044e626be5df21f7d91ca8f",
    )

    http_archive(
        name = "lz4",
        url = "https://github.com/lz4/lz4/archive/v1.9.3.zip",
        sha256 = "4ec935d99aa4950eadfefbd49c9fad863185ac24c32001162c44a683ef61b580",
        build_file = "@com_stripe_ruby_typer//third_party:lz4.BUILD",
        strip_prefix = "lz4-1.9.3",
    )

    http_archive(
        name = "pdqsort",
        url = "https://github.com/orlp/pdqsort/archive/08879029ab8dcb80a70142acb709e3df02de5d37.zip",
        sha256 = "ad8c9cd3d1abe5d566bad341bcce327a2e897b64236a7f9e74f4b9b0e7e5dc39",
        build_file = "@com_stripe_ruby_typer//third_party:pdqsort.BUILD",
        strip_prefix = "pdqsort-08879029ab8dcb80a70142acb709e3df02de5d37",
    )

    http_archive(
        name = "jemalloc",
        url = "https://github.com/jemalloc/jemalloc/archive/refs/tags/5.3.0.zip",  # 5.3.0
        sha256 = "1f35888bad9fd331f5a03445bc1bff808a59378be61fef01e9736179d76f2fab",
        build_file = "@com_stripe_ruby_typer//third_party:jemalloc.BUILD",
        strip_prefix = "jemalloc-5.3.0",
    )

    http_archive(
        name = "mimalloc",
        url = "https://github.com/microsoft/mimalloc/archive/refs/tags/v3.4.4.zip",  # 3.4.4
        sha256 = "586e2fbe471057e9a395c7ba1e81867be162ec3d1b39e87f530e59e40ccc08d6",
        build_file = "@com_stripe_ruby_typer//third_party:mimalloc.BUILD",
        strip_prefix = "mimalloc-3.4.4",
    )

    http_archive(
        name = "concurrentqueue",
        url = "https://github.com/cameron314/concurrentqueue/archive/79cec4c3bf1ca23ea4a03adfcd3c2c3659684dd2.zip",
        sha256 = "a78ff232e2996927ad6fbd015d1f15dfb20bf524a87ce2893e64dbbe1f04051e",
        build_file = "@com_stripe_ruby_typer//third_party:concurrentqueue.BUILD",
        strip_prefix = "concurrentqueue-79cec4c3bf1ca23ea4a03adfcd3c2c3659684dd2",
    )

    http_archive(
        name = "statsd",
        url = "https://github.com/romanbsd/statsd-c-client/archive/08ecca678345f157e72a1db1446facb403cbeb65.zip",
        sha256 = "825395556fb553383173e47dbce98165981d100587993292ec9d174ec40a7ba1",
        build_file = "@com_stripe_ruby_typer//third_party:statsd.BUILD",
        strip_prefix = "statsd-c-client-08ecca678345f157e72a1db1446facb403cbeb65",
    )

    http_archive(
        name = "cxxopts",
        url = "https://github.com/jarro2783/cxxopts/archive/c74846a891b3cc3bfa992d588b1295f528d43039.zip",
        sha256 = "4ba2b0a3c94e61501b974118a0fe171cd658f8efdd941e9ad82e71f48a98933a",
        build_file = "@com_stripe_ruby_typer//third_party:cxxopts.BUILD",
        strip_prefix = "cxxopts-c74846a891b3cc3bfa992d588b1295f528d43039",
    )

    http_archive(
        name = "rang",
        url = "https://github.com/agauniyal/rang/archive/v3.1.0.zip",
        sha256 = "658adeb8a36d36981d4339fc839f2deedc0e75cb421db1982041d8a0a255835d",
        build_file = "@com_stripe_ruby_typer//third_party:rang.BUILD",
        strip_prefix = "rang-3.1.0",
    )

    http_archive(
        name = "xxhash",
        url = "https://github.com/Cyan4973/xxHash/archive/v0.8.3.zip",
        sha256 = "db2c12e6f05d45546d3581b6881b25090fd65ab5194891da0b2a1a9c49beda66",
        build_file = "@com_stripe_ruby_typer//third_party:xxhash.BUILD",
        strip_prefix = "xxHash-0.8.3",
    )

    http_archive(
        name = "com_google_absl",
        url = "https://github.com/abseil/abseil-cpp/archive/20240722.0.zip",
        sha256 = "95e90be7c3643e658670e0dd3c1b27092349c34b632c6e795686355f67eca89f",
        strip_prefix = "abseil-cpp-20240722.0",
    )

    http_archive(
        name = "com_grail_bazel_compdb",
        url = "https://github.com/grailbio/bazel-compilation-database/archive/6b9329e37295eab431f82af5fe24219865403e0f.zip",
        sha256 = "6cf0dc4b40023a26787cd7cdb629dccd26e2208c8a2f19e1dde4ca10c109c86c",
        strip_prefix = "bazel-compilation-database-6b9329e37295eab431f82af5fe24219865403e0f",
    )

    http_archive(
        name = "rules_cc",
        sha256 = "bd7124a844d0403b4b353bcea34d6c8b2ba88dc26881c26c9ee668da89b71846",
        strip_prefix = "rules_cc-0.2.25",
        urls = ["https://github.com/bazelbuild/rules_cc/releases/download/0.2.25/rules_cc-0.2.25.tar.gz"],
    )

    # Based on bazel-contrib/toolchains_llvm at e79f0a3, with Sorbet changes
    # on the sorbet branch of sorbet/bazel-toolchain.
    # https://github.com/bazel-contrib/toolchains_llvm/compare/master...sorbet:bazel-toolchain:sorbet
    #
    # You can use this version of `toolchains_llvm` when tinkering locally. You'll want to run `bazel clean --expunge`
    # to ensure that your changes get picked up between builds.
    # native.local_repository(
    #     name = "toolchains_llvm",
    #     path = "../bazel-toolchain",
    # )
    http_archive(
        name = "toolchains_llvm",
        sha256 = "90a16fc6803d6e31f9102e54130cf33ca1afd2a3f353dabf5fd13545604ed4f6",
        strip_prefix = "bazel-toolchain-6cf46852a16a075c8e57b601e5580f2d2a7f817a",
        urls = ["https://github.com/sorbet/bazel-toolchain/archive/6cf46852a16a075c8e57b601e5580f2d2a7f817a.tar.gz"],
    )

    http_archive(
        name = "bazel_clang_tidy",
        url = "https://github.com/erenon/bazel_clang_tidy/archive/c4d35e0d0b838309358e57a2efed831780f85cd0.tar.gz",
        sha256 = "96da6e935ccc91045cf928dbc57f22508a2729c51f7fb3f56178017b0deb9b3c",
        strip_prefix = "bazel_clang_tidy-c4d35e0d0b838309358e57a2efed831780f85cd0",
        patches = ["@com_stripe_ruby_typer//third_party:bazel_clang_tidy/clang_tidy_BUILD.patch"],
        patch_args = ["-p1"],
    )

    http_archive(
        name = "io_bazel_rules_go",
        sha256 = "d6ab6b57e48c09523e93050f13698f708428cfd5e619252e369d377af6597707",
        url = "https://github.com/bazelbuild/rules_go/releases/download/v0.43.0/rules_go-v0.43.0.zip",
    )

    http_archive(
        name = "com_github_bazelbuild_buildtools",
        url = "https://github.com/bazelbuild/buildtools/archive/5bcc31df55ec1de770cb52887f2e989e7068301f.zip",
        sha256 = "875d0c49953e221cfc35d2a3846e502f366dfa4024b271fa266b186ca4664b37",
        strip_prefix = "buildtools-5bcc31df55ec1de770cb52887f2e989e7068301f",
    )

    # optimized version of blake2 hashing algorithm, using SSE vector extensions
    http_archive(
        name = "com_github_blake2_libb2",
        url = "https://github.com/BLAKE2/libb2/archive/fa83ddbe179912e9a7a57edf0333b33f6ff83056.zip",
        sha256 = "dd25f7ac53371c2a15761fc1689d04de2ff948ac7e213a10d13961e24b0c9ae6",
        build_file = "@com_stripe_ruby_typer//third_party:libb2.BUILD",
        strip_prefix = "libb2-fa83ddbe179912e9a7a57edf0333b33f6ff83056",
    )

    # portable reference implementation of blake2
    http_archive(
        name = "com_github_blake2_blake2",
        url = "https://github.com/BLAKE2/BLAKE2/archive/997fa5ba1e14b52c554fb03ce39e579e6f27b90c.zip",
        sha256 = "56dafe9512f65728ce7abc78900272f8bf8e95ca04439b362d2dc461927b2a17",
        build_file = "@com_stripe_ruby_typer//third_party:blake2.BUILD",
        strip_prefix = "BLAKE2-997fa5ba1e14b52c554fb03ce39e579e6f27b90c",
    )

    http_archive(
        name = "com_github_ludocode_mpack",
        url = "https://github.com/ludocode/mpack/archive/6883f6f8067d5c6dbaaddeaa47aaaaa763eea51c.zip",
        sha256 = "fb184dc169722cecf9b47bece308f70861787f4615ebdbee7383b6434cfdbc0d",
        build_file = "@com_stripe_ruby_typer//third_party:mpack.BUILD",
        strip_prefix = "mpack-6883f6f8067d5c6dbaaddeaa47aaaaa763eea51c",
    )

    http_archive(
        name = "com_github_d_bahr_crcpp",
        url = "https://github.com/d-bahr/CRCpp/archive/51fbc35ef892e98abe91a51f7320749c929d72bd.zip",
        sha256 = "57c4c127b5aa4451556969d6929cf9465a5d5481b3442ddb878d95296caeee4b",
        build_file = "@com_stripe_ruby_typer//third_party:crcpp.BUILD",
        strip_prefix = "CRCpp-51fbc35ef892e98abe91a51f7320749c929d72bd",
    )

    http_archive(
        name = "emsdk",
        # 4.0.6 is the last release with WORKSPACE support. Backport only
        # upstream's 4.0.23 binary catalogue entry to keep that integration.
        # Unpatched 4.0.6 uses Clang 21 and fails the Wasm build because it
        # rejects -Wno-gcc-install-dir-libstdcxx under -Werror. Since newer
        # binaries require a catalogue patch anyway, use 4.0.23's LLVM 22.
        # 4.0.23 is not established as the minimum working version. Remove
        # this patch when moving to Bzlmod and a matching upstream emsdk,
        # or update its catalogue entry when changing the binary version.
        sha256 = "2d3292d508b4f5477f490b080b38a34aaefed43e85258a1de72cb8dde3f8f3af",
        strip_prefix = "emsdk-4.0.6/bazel",
        url = "https://github.com/emscripten-core/emsdk/archive/4.0.6.tar.gz",
        patches = [
            "@com_stripe_ruby_typer//third_party:emsdk/emscripten_4_0_23.patch",
            # Backport https://github.com/emscripten-core/emsdk/pull/1676 to
            # the WORKSPACE-compatible layout: use the Python exec toolchain
            # instead of Apple's Python 3.9.6 (4.0.23 requires 3.10+).
            # Remove when adopting the newer upstream Bazel integration.
            "@com_stripe_ruby_typer//third_party:emsdk/hermetic_python.patch",
        ],
        patch_args = ["-p1"],
    )

    http_archive(
        name = "rules_python",
        sha256 = "690e0141724abb568267e003c7b6d9a54925df40c275a870a4d934161dc9dd53",
        strip_prefix = "rules_python-0.40.0",
        urls = ["https://github.com/bazelbuild/rules_python/releases/download/0.40.0/rules_python-0.40.0.tar.gz"],
    )

    http_archive(
        name = "rules_ragel",
        url = "https://github.com/jmillikin/rules_ragel/archive/f99f17fcad2e155646745f4827ac636a3b5d4d15.zip",
        sha256 = "f957682c6350b2e4484c433c7f45d427a86de5c8751a0d2a9836f36995fe0320",
        strip_prefix = "rules_ragel-f99f17fcad2e155646745f4827ac636a3b5d4d15",
        # Ragel 6.11 still triggers the memmove diagnostic. Ragel 7.1.0's
        # void* casts avoid it without changing relocation semantics; revisit
        # the suppression if upgrading, with separate codegen validation.
        patches = ["@com_stripe_ruby_typer//third_party:rules_ragel/generator_copts.patch"],
        patch_args = ["-p1"],
    )

    http_archive(
        name = "rules_bison",
        url = "https://github.com/jmillikin/rules_bison/archive/478079b28605a38000eaf83719568d756b3383a0.zip",
        sha256 = "d662d200f4e2a868f6873d666402fa4d413f07ba1a433591c5f60ac601157fb9",
        strip_prefix = "rules_bison-478079b28605a38000eaf83719568d756b3383a0",
    )

    http_archive(
        name = "bison_src",
        build_file = "@com_stripe_ruby_typer//third_party:bison.BUILD",
        urls = [
            "https://mirror.bazel.build/ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz",
            "https://mirrors.kernel.org/gnu/bison/bison-3.8.2.tar.xz",
            "https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz",
        ],
        sha256 = "9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2",
        strip_prefix = "bison-3.8.2",
        patches = [
            "@com_stripe_ruby_typer//third_party/bison:emplace-stack-symbols.patch",
            "@com_stripe_ruby_typer//third_party/bison:reserve-stack-capacity.patch",
        ],
        patch_args = ["-p1"],
    )

    http_archive(
        name = "rules_m4",
        url = "https://github.com/jmillikin/rules_m4/releases/download/v0.2.1/rules_m4-v0.2.1.tar.xz",
        sha256 = "f59f75ac8a315d7647a2d058d324a87ff9ebbc4bf5c7a61b08d58da119a7fb43",
        # The pinned overlay assumes Intel's long-double layout on Darwin.
        # Remove when rules_m4 supplies ARM64-aware gnulib configuration.
        patches = ["@com_stripe_ruby_typer//third_party:rules_m4/darwin_long_double.patch"],
        patch_args = ["-p1"],
    )

    http_archive(
        name = "cpp_subprocess",
        url = "https://github.com/arun11299/cpp-subprocess/archive/9c624ce4e3423cce9f148bafbae56abfd6437ea0.zip",
        sha256 = "1810d1ec80f3c319dcbb530443b264b9a32a449b5a5d3630076e473648bba8cc",
        build_file = "@com_stripe_ruby_typer//third_party:cpp_subprocess.BUILD",
        strip_prefix = "cpp-subprocess-9c624ce4e3423cce9f148bafbae56abfd6437ea0",
    )

    http_archive(
        name = "bazel_skylib",
        sha256 = "37cdfbc6faefea94f7b37760a305c98c08981116c2bc9e821e3b423221fad8c8",
        url = "https://github.com/bazelbuild/bazel-skylib/releases/download/1.9.2/bazel-skylib-1.9.2.tar.gz",
    )

    http_archive(
        name = "aspect_bazel_lib",
        sha256 = "357dad9d212327c35d9244190ef010aad315e73ffa1bed1a29e20c372f9ca346",
        strip_prefix = "bazel-lib-2.7.0",
        url = "https://github.com/aspect-build/bazel-lib/releases/download/v2.7.0/bazel-lib-v2.7.0.tar.gz",
    )

    shellcheck_version = "0.11.0"
    http_archive(
        name = "shellcheck_linux_x86_64",
        url = "https://github.com/koalaman/shellcheck/releases/download/v{0}/shellcheck-v{0}.linux.x86_64.tar.xz".format(shellcheck_version),
        build_file = "@com_stripe_ruby_typer//third_party:shellcheck.BUILD",
        sha256 = "8c3be12b05d5c177a04c29e3c78ce89ac86f1595681cab149b65b97c4e227198",
        strip_prefix = "shellcheck-v{}".format(shellcheck_version),
    )
    http_archive(
        name = "shellcheck_darwin_x86_64",
        url = "https://github.com/koalaman/shellcheck/releases/download/v{0}/shellcheck-v{0}.darwin.x86_64.tar.xz".format(shellcheck_version),
        build_file = "@com_stripe_ruby_typer//third_party:shellcheck.BUILD",
        sha256 = "3c89db4edcab7cf1c27bff178882e0f6f27f7afdf54e859fa041fca10febe4c6",
        strip_prefix = "shellcheck-v{}".format(shellcheck_version),
    )
    http_archive(
        name = "shellcheck_linux_aarch64",
        url = "https://github.com/koalaman/shellcheck/releases/download/v{0}/shellcheck-v{0}.linux.aarch64.tar.xz".format(shellcheck_version),
        build_file = "@com_stripe_ruby_typer//third_party:shellcheck.BUILD",
        sha256 = "12b331c1d2db6b9eb13cfca64306b1b157a86eb69db83023e261eaa7e7c14588",
        strip_prefix = "shellcheck-v{}".format(shellcheck_version),
    )
    http_archive(
        name = "shellcheck_darwin_arm64",
        url = "https://github.com/koalaman/shellcheck/releases/download/v{0}/shellcheck-v{0}.darwin.aarch64.tar.xz".format(shellcheck_version),
        build_file = "@com_stripe_ruby_typer//third_party:shellcheck.BUILD",
        sha256 = "56affdd8de5527894dca6dc3d7e0a99a873b0f004d7aabc30ae407d3f48b0a79",
        strip_prefix = "shellcheck-v{}".format(shellcheck_version),
    )

    # Needed to build CMake projects
    http_archive(
        name = "rules_foreign_cc",
        url = "https://github.com/bazelbuild/rules_foreign_cc/archive/d74623f0ad47f4e375de81baa454eb106715a416.zip",
        sha256 = "47b61d25dd52bdaa1d571dab6705d076f05ba3d7a1bbbfed36145f8281c0403f",
        strip_prefix = "rules_foreign_cc-d74623f0ad47f4e375de81baa454eb106715a416",
        # Bootstrap Make needs -o for both names of Darwin's libtool.
        # Merged upstream: https://github.com/bazel-contrib/rules_foreign_cc/pull/1601.
        # Once Bazel is >= 7.7.1, upgrade rules_foreign_cc and remove this patch.
        patches = ["@com_stripe_ruby_typer//third_party:rules_foreign_cc/llvm_libtool_darwin.patch"],
        patch_args = ["-p1"],
    )

    http_archive(
        name = "rbs_parser",
        url = "https://github.com/ruby/rbs/archive/23daeea3f8075170788b24daba0cddd51488c54f.zip",
        sha256 = "6fbc98642ae13c24997aeb80709ef8f9dbe2f480786c891b090d652cb8d14489",
        strip_prefix = "rbs-23daeea3f8075170788b24daba0cddd51488c54f",
        build_file = "@com_stripe_ruby_typer//third_party:rbs_parser.BUILD",
    )
