load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")

cc_binary(
    name = "spike",
    srcs = ["spike.cc"],
    deps = [
        "@boost.asio",
        "@boost.beast",
    ],
)

cc_library(
    name = "control",
    srcs = [
        "commands.cc",
        "json_util.cc",
        "problem.cc",
        "router.cc",
    ],
    hdrs = [
        "commands.h",
        "json_util.h",
        "problem.h",
        "router.h",
        "runtime_iface.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        "//src/data",
        "//src/plugin:schema",
        "@nlohmann_json//:json",
    ],
)

cc_library(
    name = "web_assets_stub",
    srcs = ["web_assets_stub.cc"],
    hdrs = ["static_assets.h"],
    visibility = ["//visibility:public"],
)

genrule(
    name = "generate_web_assets",
    srcs = ["//web:dist"],
    outs = ["web_assets.cc"],
    cmd = "python3 $(location gen_web_assets.py) $(location //web:dist) $@",
    tags = [
        "manual",
        "no-sandbox",
        "requires-network",
    ],
    tools = ["gen_web_assets.py"],
)

cc_library(
    name = "web_assets",
    srcs = [":generate_web_assets"],
    hdrs = ["static_assets.h"],
    tags = ["manual"],
    visibility = ["//visibility:public"],
)

cc_test(
    name = "control_test",
    srcs = ["control_test.cc"],
    deps = [
        ":control",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "server",
    srcs = [
        "http_session.cc",
        "server.cc",
        "static_assets.cc",
        "ws/frames.cc",
        "ws/hub.cc",
        "ws/session.cc",
    ],
    hdrs = [
        "http_session.h",
        "server.h",
        "static_assets.h",
        "ws/frames.h",
        "ws/hub.h",
        "ws/session.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":control",
        "//src/core",
        "//src/data",
        "@boost.asio",
        "@boost.beast",
    ],
)

cc_test(
    name = "http_test",
    srcs = ["http_test.cc"],
    deps = [
        ":server",
        ":web_assets_stub",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "integration_test",
    srcs = ["integration_test.cc"],
    data = ["//src/testkit:fixture_plugin.so"],
    deps = [
        ":server",
        ":web_assets_stub",
        "//src/cli:runtime",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "ws_test",
    srcs = ["ws_test.cc"],
    deps = [
        ":server",
        ":web_assets_stub",
        "@googletest//:gtest_main",
    ],
)
