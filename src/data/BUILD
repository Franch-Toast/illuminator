load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "data",
    srcs = [
        "aggregator.cc",
        "batch_builder.cc",
        "codec.cc",
        "downsampler.cc",
        "series_registry.cc",
    ],
    hdrs = [
        "aggregator.h",
        "batch_builder.h",
        "codec.h",
        "downsampler.h",
        "retention.h",
        "series_registry.h",
        "status_map.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        "//src/abi:il_plugin",
        "//src/core",
    ],
)

cc_test(
    name = "data_test",
    srcs = ["data_test.cc"],
    deps = [
        ":data",
        "@googletest//:gtest_main",
    ],
)
