load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:version.bzl", "version_header")

version_header(
    name = "gen_version_header",
    out = "common/version_generated.h",
)

cc_library(
    name = "version",
    hdrs = ["common/version_generated.h"],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
)

cc_library(
    name = "common",
    hdrs = [
        "common/config.h",
        "common/logging.h",
        "common/proc_fs.h",
        "common/proc_reader.h",
        "common/status.h",
        "common/string_util.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "@nlohmann_json//:json",
        "@spdlog",
    ],
)

cc_library(
    name = "memory",
    hdrs = [
        "memory/arena.h",
        "memory/lock_free_queue.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
)

cc_library(
    name = "threading",
    hdrs = [
        "threading/thread_pool.h",
        "threading/thread_util.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
)

cc_library(
    name = "data",
    hdrs = [
        "common/data_batch.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":common",
        ":memory",
    ],
)

cc_library(
    name = "serialization",
    hdrs = ["common/json_serializer.h"],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":data",
        "@nlohmann_json//:json",
    ],
)

# 平台无关事件循环接口（Watch/Unwatch、定时器、Post）。
cc_library(
    name = "event_loop",
    hdrs = ["engine/event_loop.h"],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":common"],
)

# Linux 后端：epoll + eventfd + timerfd。核心头文件不包含 Linux 原生头。
cc_library(
    name = "event_loop_linux",
    srcs = ["platform/linux/event_loop_linux.cc"],
    hdrs = ["platform/linux/event_loop_linux.h"],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":common",
        ":event_loop",
        ":threading",
    ],
)

# 平台选择层：Linux 使用 epoll 后端；其他平台在实现完成前为空依赖，
# CreatePlatformEventLoop 会返回不可用实现（后续按同一接口补充）。
cc_library(
    name = "platform_event_loop",
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = select({
        "@platforms//os:linux": [":event_loop_linux"],
        "//conditions:default": [":event_loop"],
    }),
)

cc_library(
    name = "pipeline_protocol",
    hdrs = ["engine/pipeline_event.h", "engine/output.h"],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":common", ":data"],
)

cc_library(
    name = "engine",
    srcs = [
        "engine/pipeline.cc",
        "engine/detail/pipeline_executor.cc",
    ],
    hdrs = [
        "engine/async_channel.h",
        "engine/infrastructure_manager.h",
        "engine/pid_manager.h",
        "engine/pipeline.h",
        "engine/detail/pipeline_executor.h",
        "engine/detail/executor_callbacks.h",
        "engine/self_observability.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":pipeline_protocol",
        ":common",
        ":data",
        ":event_loop",
        ":memory",
        ":platform_event_loop",
        ":threading",
    ],
)

# 测试辅助库：手动时钟、同步原语与 /proc 文本样例。
# 只供测试和手动执行器使用，生产 target 不应依赖它。
cc_library(
    name = "testing",
    hdrs = [
        "testing/fake_proc_fs.h",
        "testing/fixtures.h",
        "testing/latch.h",
        "testing/manual_clock.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":common"],
)

cc_library(
    name = "yaml_config",
    hdrs = [
        "common/yaml_config_loader.h",
    ],
    include_prefix = "core",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":common",
        "@yaml_cpp//:yaml-cpp",
    ],
)
