load("@rules_cc//cc:defs.bzl", "cc_library")
cc_library(
    name = "api",
    hdrs = ["api/module_api.h"],
    include_prefix = "modules",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = ["//src/core:workflow"],
)
cc_library(
    name = "infra",
    srcs = ["infra/module_manager.cc"],
    hdrs = ["infra/module_manager.h", "infra/module_registry.h", "infra/so_loader.h"],
    include_prefix = "modules",
    strip_include_prefix = "",
    linkopts = ["-ldl"],
    visibility = ["//visibility:public"],
    deps = [":api", "//src/core:engine", "//src/core:common"],
)
cc_library(
    name = "builtin",
    srcs = ["infra/builtin_modules.cc"],
    hdrs = ["infra/builtin_modules.h"],
    include_prefix = "modules",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":infra", "//src/collectors:system_cpu", "//src/collectors:system_memory",
        "//src/collectors:system_disk", "//src/collectors:system_network",
        "//src/collectors:process_cpu", "//src/collectors:on_cpu_profile",
        "//src/processing:stack_symbolizer", "//src/outputs:recording_sink",
        "//src/outputs:folded_stack",
    ],
)
