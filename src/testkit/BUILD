load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")

cc_library(
    name = "testkit",
    srcs = [
        "fake_host.cc",
        "scripted_reactor.cc",
    ],
    hdrs = [
        "fake_host.h",
        "manual_clock.h",
        "scripted_reactor.h",
    ],
    visibility = [
        "//src/core:__pkg__",
        "//src/plugin:__pkg__",
        "//src/testkit:__pkg__",
    ],
    deps = [
        "//src/abi:il_plugin",
        "//src/core",
    ],
)

cc_test(
    name = "fake_host_test",
    srcs = ["fake_host_test.cc"],
    deps = [
        ":testkit",
        "@googletest//:gtest_main",
    ],
)

cc_binary(
    name = "fixture_plugin.so",
    srcs = ["fixture_plugin.c"],
    copts = [
        "-std=c99",
        "-fvisibility=hidden",
    ],
    linkshared = True,
    visibility = [
        "//src/plugin:__pkg__",
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
    deps = ["//src/abi:il_plugin"],
)

cc_binary(
    name = "fixture_null_entry.so",
    srcs = ["fixture_plugin.c"],
    copts = [
        "-std=c99",
        "-fvisibility=hidden",
        "-DIL_FIXTURE_NULL_ENTRY",
    ],
    linkshared = True,
    visibility = [
        "//src/plugin:__pkg__",
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
    deps = ["//src/abi:il_plugin"],
)

cc_binary(
    name = "fixture_no_entry.so",
    srcs = ["fixture_plugin.c"],
    copts = [
        "-std=c99",
        "-fvisibility=hidden",
        "-DIL_FIXTURE_NO_ENTRY",
    ],
    linkshared = True,
    visibility = [
        "//src/plugin:__pkg__",
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
    deps = ["//src/abi:il_plugin"],
)
