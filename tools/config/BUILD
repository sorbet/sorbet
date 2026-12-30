package(default_visibility = ["//visibility:public"])

config_setting(
    name = "darwin_x86_64",
    constraint_values = [
        "@platforms//os:osx",
        "@platforms//cpu:x86_64",
    ],
)

config_setting(
    name = "linux_x86_64",
    constraint_values = [
        "@platforms//os:linux",
        "@platforms//cpu:x86_64",
    ],
)

config_setting(
    name = "linux_arm64",
    constraint_values = [
        "@platforms//os:linux",
        "@platforms//cpu:arm64",
    ],
)

config_setting(
    name = "opt",
    values = {"compilation_mode": "opt"},
)

config_setting(
    name = "wasm_opt",
    constraint_values = ["@platforms//cpu:wasm32"],
    values = {"compilation_mode": "opt"},
)

config_setting(
    name = "table_lexer_opt",
    values = {
        "compilation_mode": "opt",
        "features": "sorbet_table_lexer",
    },
)

config_setting(
    name = "dbg",
    values = {"compilation_mode": "dbg"},
)

config_setting(
    name = "fastbuild",
    values = {"compilation_mode": "fastbuild"},
)

config_setting(
    name = "sanitized",
    values = {
        "define": "unsanitized=false",
    },
)

config_setting(
    name = "linkshared",
    constraint_values = [
        "@platforms//os:linux",
    ],
    values = {
        "define": "linkshared=true",
    },
)

config_setting(
    name = "release",
    values = {
        "define": "release=true",
    },
)

config_setting(
    name = "jit_enabled",
    values = {
        "define": "jit_enabled=true",
    },
)
