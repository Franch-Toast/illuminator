load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "core",
    srcs = [
        "backpressure.cc",
        "lifecycle.cc",
        "logging.cc",
        "scheduler.cc",
        "thread_pool.cc",
        "timer_service.cc",
        "watchdog.cc",
    ],
    hdrs = glob(["*.h"]),
    visibility = ["//visibility:public"],
    deps = [
        "//src/abi:il_plugin",
        "@spdlog",
    ],
)

cc_test(
    name = "backpressure_test",
    srcs = ["backpressure_test.cc"],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "lifecycle_test",
    srcs = ["lifecycle_test.cc"],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "scheduler_test",
    srcs = ["scheduler_test.cc"],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "thread_pool_test",
    srcs = ["thread_pool_test.cc"],
    deps = [
        ":core",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "watchdog_test",
    srcs = ["watchdog_test.cc"],
    deps = [
        ":core",
        "//src/testkit",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "timer_service_test",
    srcs = ["timer_service_test.cc"],
    deps = [
        ":core",
        "//src/testkit",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "reactor_test",
    srcs = ["reactor_test.cc"],
    target_compatible_with = ["@platforms//os:linux"],
    deps = [
        ":core",
        "//src/core/platform/posix",
        "//src/testkit",
        "@googletest//:gtest_main",
    ],
)
