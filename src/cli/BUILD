load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")

cc_library(
    name = "runtime",
    srcs = [
        "config.cc",
        "runtime.cc",
        "scanner.cc",
        "scheduler_runner.cc",
    ],
    hdrs = [
        "config.h",
        "runtime.h",
        "scanner.h",
        "scheduler_runner.h",
    ],
    visibility = ["//src/server:__pkg__"],
    deps = [
        "//src/core",
        "//src/core/platform/posix",
        "//src/data",
        "//src/plugin",
        "//src/plugin:schema",
        "//src/server",
        "@nlohmann_json//:json",
        "@yaml-cpp//:yaml-cpp",
    ],
)

cc_library(
    name = "entry",
    srcs = [
        "commands.cc",
        "logging.cc",
        "main.cc",
        "supervisor.cc",
    ],
    hdrs = [
        "commands.h",
        "logging.h",
        "supervisor.h",
    ],
    deps = [
        ":runtime",
        "//src/server",
        "@boost.asio",
        "@boost.beast",
    ],
)

cc_binary(
    name = "illuminator",
    linkopts = ["-rdynamic"],
    deps = [
        ":entry",
        "//src/server:web_assets_stub",
    ],
)

cc_binary(
    name = "illuminator_web",
    linkopts = ["-rdynamic"],
    tags = ["manual"],
    deps = [
        ":entry",
        "//src/server:web_assets",
    ],
)

cc_test(
    name = "runtime_test",
    srcs = ["runtime_test.cc"],
    data = [
        ":timing_fixture.so",
        "//src/testkit:fixture_plugin.so",
    ],
    deps = [
        ":runtime",
        "//src/core",
        "//src/core/platform/posix",
        "//src/plugin",
        "//src/server:control",
        "//src/server:web_assets_stub",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    deps = [
        ":runtime",
        "//src/server:web_assets_stub",
        "@googletest//:gtest_main",
    ],
)

cc_binary(
    name = "timing_fixture.so",
    srcs = ["timing_fixture.c"],
    copts = [
        "-std=c99",
        "-fvisibility=hidden",
    ],
    linkshared = True,
    deps = ["//src/abi:il_plugin"],
)
