load("@rules_cc//cc:defs.bzl", "cc_library")

# 动态扩展 SDK 只依赖公共 Pipeline 契约。
cc_library(
    name = "api",
    hdrs = ["api/pipeline_api.h"],
    include_prefix = "pipelines",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = ["//src/core:engine"],
)

# 管理面不知道具体采集业务，仅依赖注册表和公共基类。
cc_library(
    name = "infra",
    srcs = ["infra/pipeline_manager.cc"],
    hdrs = [
        "infra/pipeline_manager.h",
        "infra/pipeline_registry.h",
        "infra/so_loader.h",
    ],
    include_prefix = "pipelines",
    strip_include_prefix = "",
    linkopts = ["-ldl"],
    visibility = ["//visibility:public"],
    deps = [":api", "//src/core:engine", "//src/core:common"],
)

# 具体业务子类拥有采集与处理组件，不依赖工厂或管理器。
cc_library(
    name = "business",
    hdrs = ["metric_pipeline.h", "on_cpu_profile_pipeline.h"],
    include_prefix = "pipelines",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:engine",
        "//src/collectors:system_cpu",
        "//src/collectors:system_memory",
        "//src/collectors:system_disk",
        "//src/collectors:system_network",
        "//src/collectors:process_cpu",
        "//src/collectors:on_cpu_profile",
        "//src/processing:stack_symbolizer",
    ],
)

# 注册入口只把业务/输出类型映射到工厂，不承载业务流程。
cc_library(
    name = "builtin",
    srcs = ["infra/builtin_pipelines.cc"],
    hdrs = ["infra/builtin_pipelines.h"],
    include_prefix = "pipelines",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":business",
        ":infra",
        "//src/outputs:recording_sink",
        "//src/outputs:folded_stack",
    ],
)
