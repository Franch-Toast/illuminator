load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

# ============================================================================
# 普通处理组件的构建依赖
# ============================================================================

cc_library(
    name = "stack_symbolizer",
    hdrs = ["stack_symbolizer/stack_symbolizer_processor.h"],
    include_prefix = "processing",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:common",
        "//src/core:data",
        "//src/core:pipeline_protocol",
        ":common_utils",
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

cc_library(
    name = "common_utils",
    hdrs = ["common/stack_symbol_resolver.h"],
    include_prefix = "processing",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = ["//src/core:common"],
)
