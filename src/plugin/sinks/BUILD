load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

# Standalone recording output; independent of any application or server.
cc_library(
    name = "recording_sink",
    hdrs = ["recording_sink/recording_sink.h"],
    include_prefix = "plugin/sinks",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:common",
        "//src/core:serialization",
        "//src/plugin:api",
        "@nlohmann_json//:json",
    ],
)

cc_library(
    name = "folded_stack",
    hdrs = ["folded_stack/folded_stack_sink.h"],
    include_prefix = "plugin/sinks",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:common",
        "//src/core:data",
        "//src/plugin:api",
    ],
)

cc_test(
    name = "folded_stack_test",
    srcs = ["folded_stack/folded_stack_test.cc"],
    deps = [
        ":folded_stack",
        "@googletest//:gtest_main",
    ],
)
