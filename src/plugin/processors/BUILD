load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

# ============================================================================
# Processor 插件 BUILD 文件
# ============================================================================

cc_library(
    name = "stack_symbolizer",
    hdrs = ["stack_symbolizer/stack_symbolizer_processor.h"],
    include_prefix = "plugin/processors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:common",
        "//src/core:data",
        "//src/plugin:api",
        "//src/plugin:common_utils",
    ],
)

cc_test(
    name = "stack_symbolizer_test",
    srcs = ["stack_symbolizer/stack_symbolizer_test.cc"],
    deps = [
        ":stack_symbolizer",
        "@googletest//:gtest_main",
    ],
)
