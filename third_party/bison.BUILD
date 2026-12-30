load("@rules_foreign_cc//foreign_cc:defs.bzl", "configure_make")

filegroup(
    name = "srcs",
    srcs = glob(["**"]),
)

configure_make(
    name = "bison",
    build_data = [
        "@com_stripe_ruby_typer//third_party/bison:config.site",
        "@rules_m4//m4:current_m4_toolchain",
    ],
    configure_options = [
        # We don't care about translated error messages
        "--disable-nls",
        # Do not search optional installation prefixes for libtextstyle.
        "--without-libtextstyle-prefix",
    ],
    env = {
        "CONFIG_SITE": "$(execpath @com_stripe_ruby_typer//third_party/bison:config.site)",
        "M4": "$(execpath @rules_m4//m4:current_m4_toolchain)",
    },
    lib_source = ":srcs",
    out_binaries = ["bison"],
    out_data_dirs = ["share/bison"],
)

filegroup(
    name = "install",
    srcs = [":bison"],
    output_group = "gen_dir",
    visibility = ["//visibility:public"],
)
