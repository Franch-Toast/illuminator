load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_test")
cc_test(
    name = "module_registry_test",
    srcs = ["module_registry_test.cc"],
    deps = ["//src/modules:infra", "@googletest//:gtest_main"],
)
cc_test(
    name = "module_manager_test",
    srcs = ["module_manager_test.cc"],
    deps = ["//src/modules:infra", "//src/core/engine/test:workflow_test_support", "@googletest//:gtest_main"],
)
cc_binary(
    name = "test_module.so",
    srcs = ["test_module.cc"],
    testonly = True,
    linkshared = True,
    visibility = ["//src/cli:__pkg__"],
    deps = ["//src/modules:api"],
)
cc_binary(
    name = "test_api1_plugin.so",
    srcs = ["test_api1_plugin.cc"],
    testonly = True,
    linkshared = True,
    visibility = ["//src/cli:__pkg__"],
)
