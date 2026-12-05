load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "publication",
    hdrs = ["publication.h"],
    visibility = ["//src/server:__pkg__"],
    deps = ["//src/data"],
)

cc_library(
    name = "runtime",
    srcs = [
        "config.cc",
        "metric_store.cc",
        "runtime.cc",
        "scanner.cc",
        "scheduler_runner.cc",
    ],
    hdrs = [
        "config.h",
        "metric_store.h",
        "runtime.h",
        "scanner.h",
        "scheduler_runner.h",
    ],
    visibility = [
        "//src/cli:__pkg__",
        "//src/server:__pkg__",
    ],
    deps = [
        ":publication",
        "//src/control",
        "//src/core",
        "//src/core/platform/posix",
        "//src/data",
        "//src/plugin",
        "//src/plugin:schema",
        "@yaml-cpp//:yaml-cpp",
    ],
)

cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    deps = [
        ":runtime",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "runtime_test",
    srcs = ["runtime_test.cc"],
    data = ["//src/testkit:fixture_plugin.so"],
    deps = [
        ":runtime",
        "//src/control",
        "//src/core",
        "//src/core/platform/posix",
        "//src/plugin",
        "@googletest//:gtest_main",
    ],
)
