load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "catalog_iface",
    hdrs = ["catalog_iface.h"],
    visibility = [
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
)

cc_library(
    name = "lifecycle_iface",
    hdrs = ["lifecycle_iface.h"],
    visibility = [
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
)

cc_library(
    name = "plugin",
    srcs = [
        "catalog.cc",
        "host_services.cc",
        "lifecycle.cc",
        "loader.cc",
        "unload_policy.cc",
    ],
    hdrs = [
        "catalog.h",
        "host_services.h",
        "lifecycle.h",
        "loader.h",
        "unload_policy.h",
    ],
    linkopts = select({
        "@platforms//os:linux": ["-ldl"],
        "//conditions:default": [],
    }),
    visibility = ["//src/runtime:__pkg__"],
    deps = [
        ":catalog_iface",
        ":lifecycle_iface",
        ":schema",
        "//src/abi:il_plugin",
        "//src/core",
        "//src/data",
    ],
)

cc_library(
    name = "schema",
    srcs = [
        "config_validator.cc",
        "schema.cc",
    ],
    hdrs = ["schema.h"],
    visibility = [
        "//src/runtime:__pkg__",
        "//src/server:__pkg__",
    ],
    deps = [
        "//src/data",
        "@nlohmann_json//:json",
    ],
)

cc_test(
    name = "plugin_test",
    srcs = ["plugin_test.cc"],
    data = [
        "//src/testkit:fixture_no_entry.so",
        "//src/testkit:fixture_null_entry.so",
        "//src/testkit:fixture_plugin.so",
    ],
    target_compatible_with = ["@platforms//os:linux"],
    deps = [
        ":plugin",
        "//src/data",
        "//src/testkit",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "host_services_test",
    srcs = ["host_services_test.cc"],
    deps = [
        ":plugin",
        "//src/testkit",
        "@googletest//:gtest_main",
    ],
)
