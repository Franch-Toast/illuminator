load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_test(
    name = "event_loop_test",
    srcs = ["event_loop_test.cc"],
    deps = [
        "//src/core:event_loop",
        "//src/core:platform_event_loop",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "async_channel_test",
    srcs = ["async_channel_test.cc"],
    deps = [
        "//src/core:engine",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "data_batch_test",
    srcs = ["data_batch_test.cc"],
    deps = [
        "//src/core:engine",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "pipeline_integration_test",
    srcs = ["pipeline_integration_test.cc", "executor_test_support.h"],
    deps = [
        "//src/core:common",
        "//src/core:engine",
        "//src/core:pipeline_protocol",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "infrastructure_manager_test",
    srcs = ["infrastructure_manager_test.cc"],
    deps = [
        "//src/core:engine",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "pid_manager_test",
    srcs = ["pid_manager_test.cc"],
    # PidManager 是历史遗留组件，直接调用 libbpf 更新 PID map；
    # 核心 engine target 不再链接 libbpf，因此该测试单独声明依赖。
    linkopts = ["-lbpf"],
    deps = [
        "//src/core:engine",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "pipeline_dynamic_sink_test",
    srcs = ["pipeline_dynamic_sink_test.cc", "executor_test_support.h"],
    deps = [
        "//src/core:engine",
        "//src/core:pipeline_protocol",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "stress_test",
    srcs = ["stress_test.cc", "executor_test_support.h"],
    deps = [
        "//src/core:engine",
        "//src/core:pipeline_protocol",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "pipeline_shutdown_test",
    srcs = ["pipeline_shutdown_test.cc", "executor_test_support.h"],
    deps = [
        "//src/core:engine",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "executor_test_support",
    testonly = True,
    hdrs = ["executor_test_support.h"],
    visibility = ["//src/pipelines/test:__pkg__"],
    deps = ["//src/core:engine", "//src/core:pipeline_protocol"],
)
