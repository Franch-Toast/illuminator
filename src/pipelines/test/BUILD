load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_test")
cc_test(
    name = "pipeline_registry_test",
    srcs = ["pipeline_registry_test.cc"],
    deps = ["//src/pipelines:infra", "@googletest//:gtest_main"],
)
cc_test(
    name = "pipeline_manager_test",
    srcs = ["pipeline_manager_test.cc", "callback_pipeline.h"],
    deps = ["//src/pipelines:infra", "//src/core/engine/test:executor_test_support", "@googletest//:gtest_main"],
)
cc_binary(
    name = "test_pipeline.so",
    srcs = ["test_pipeline.cc"],
    testonly = True,
    linkshared = True,
    visibility = ["//src/cli:__pkg__"],
    deps = ["//src/pipelines:api"],
)
cc_binary(
    name = "test_api1_plugin.so",
    srcs = ["test_api1_plugin.cc"],
    testonly = True,
    linkshared = True,
    visibility = ["//src/cli:__pkg__"],
)

cc_test(
    name = "pipeline_business_test",
    srcs = ["pipeline_business_test.cc"],
    deps = ["//src/pipelines:business", "//src/core/engine/test:executor_test_support", "@googletest//:gtest_main"],
)
cc_binary(
    name = "test_api3_pipeline.so",
    srcs = ["test_api3_pipeline.cc"],
    testonly = True,
    linkshared = True,
    visibility = ["//src/cli:__pkg__"],
)
