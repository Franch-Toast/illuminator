load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "control",
    srcs = [
        "commands.cc",
        "features.cc",
        "json_util.cc",
        "read_model.cc",
    ],
    hdrs = [
        "commands.h",
        "features.h",
        "json_util.h",
        "read_model.h",
        "view.h",
    ],
    visibility = [
        "//src/cli:__pkg__",
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
    deps = ["@nlohmann_json//:json"],
)

cc_test(
    name = "commands_test",
    srcs = ["commands_test.cc"],
    deps = [
        ":control",
        "@googletest//:gtest_main",
    ],
)
