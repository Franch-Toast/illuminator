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
        "problem.cc",
        "router.cc",
    ],
    hdrs = [
        "problem.h",
        "router.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        "//src/control",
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
        "//src/control",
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
        "//src/control",
        "//src/core",
        "//src/data",
        "//src/runtime:publication",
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
        "//src/runtime",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "ws_test",
    srcs = ["ws_test.cc"],
    data = ["//web:src/tests/fixtures/ws-v2-hello.hex"],
    deps = [
        ":server",
        ":web_assets_stub",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "runtime_integration_test",
    srcs = ["runtime_integration_test.cc"],
    data = [
        "//src/cli:timing_fixture.so",
        "//src/plugins/cpu_proc",
        "//src/testkit:fixture_plugin.so",
    ],
    deps = [
        ":server",
        ":web_assets_stub",
        "//src/control",
        "//src/core",
        "//src/runtime",
        "@googletest//:gtest_main",
    ],
)
