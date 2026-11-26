load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "il_plugin",
    hdrs = ["il_plugin.h"],
    includes = [".."],
    visibility = ["//visibility:public"],
)

cc_test(
    name = "c99_syntax_test",
    srcs = ["c99_syntax_test.c"],
    copts = ["-std=c99"],
    deps = [":il_plugin"],
)

cc_test(
    name = "cpp17_syntax_test",
    srcs = ["cpp17_syntax_test.cc"],
    copts = ["-std=c++17"],
    deps = [":il_plugin"],
)
