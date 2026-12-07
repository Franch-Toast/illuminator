load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")
load("//:build/plugin.bzl", "plugin_so")

package(default_visibility = ["//visibility:public"])

exports_files([
    "config.schema.json",
    "metric.schema.json",
    "ui.schema.json",
])

[
    genrule(
        name = schema + "_schema",
        srcs = [schema + ".schema.json"],
        outs = [schema + "_schema.h"],
        cmd = "python3 $(location //tools:json_to_c_header.py) --input $< --output $@ --symbol cpu_proc_" + schema + "_schema",
        tools = ["//tools:json_to_c_header.py"],
    )
    for schema in [
        "config",
        "metric",
        "ui",
    ]
]

plugin_so(
    name = "cpu_proc",
    srcs = [
        "config.c",
        "config.h",
        "cpu_proc.c",
        "proc_stat.c",
        "proc_stat.h",
        ":config_schema",
        ":metric_schema",
        ":ui_schema",
    ],
    copts = ["-std=c11"],
    deps = ["//src/abi:il_plugin"],
)

cc_library(
    name = "proc_stat",
    srcs = ["proc_stat.c"],
    hdrs = ["proc_stat.h"],
    copts = ["-std=c11"],
)

cc_test(
    name = "proc_stat_test",
    size = "small",
    srcs = ["proc_stat_test.cc"],
    data = glob(["testdata/**"]),
    deps = [
        ":proc_stat",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "plugin_test",
    size = "small",
    srcs = ["plugin_test.cc"],
    data = [":cpu_proc"],
    linkopts = ["-ldl"],
    deps = [
        "//src/abi:il_plugin",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "e2e",
    size = "small",
    srcs = ["plugin_test.cc"],
    data = [":cpu_proc"],
    defines = ["CPU_PROC_REAL_PROC_TEST"],
    linkopts = ["-ldl"],
    target_compatible_with = ["@platforms//os:linux"],
    deps = [
        "//src/abi:il_plugin",
        "@googletest//:gtest_main",
    ],
)
