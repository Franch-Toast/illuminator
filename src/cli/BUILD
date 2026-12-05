load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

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
        "//src/runtime",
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

cc_binary(
    name = "timing_fixture.so",
    testonly = True,
    srcs = ["timing_fixture.c"],
    copts = [
        "-std=c99",
        "-fvisibility=hidden",
    ],
    linkshared = True,
    visibility = ["//src/server:__pkg__"],
    deps = ["//src/abi:il_plugin"],
)
