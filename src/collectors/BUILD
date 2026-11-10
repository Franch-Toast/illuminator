load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")
load("//src/ebpf_common:bpf_probe.bzl", "bpf_skeleton")

# eBPF 后端只在 --config=ebpf（--define=illuminator_ebpf=true）时参与构建。
config_setting(
    name = "ebpf_enabled",
    define_values = {"illuminator_ebpf": "true"},
)

bpf_skeleton(
    name = "on_cpu_profile",
    src = "on_cpu_profile/on_cpu_profile.bpf.c",
)

# ============================================================================
# /proc 指标采集组件
# ============================================================================
# 五个组件都是 header-only 实现（解析与采集逻辑内联），由
# modules/infra/builtin_modules.cc 统一注册。公共的配置校验、批次构造、
# 基线/暂停逻辑放在 :source_common，避免复制。
# ============================================================================

cc_library(
    name = "source_common",
    hdrs = [
        "common/metric_source_base.h",
        "common/metric_util.h",
    ],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:common",
        "//src/core:data",
        "//src/core:workflow",
    ],
)

cc_library(
    name = "system_cpu",
    hdrs = ["system_cpu/system_cpu_source.h"],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":source_common"],
)

cc_library(
    name = "system_memory",
    hdrs = ["system_memory/system_memory_source.h"],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":source_common"],
)

cc_library(
    name = "system_disk",
    hdrs = ["system_disk/system_disk_source.h"],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":source_common"],
)

cc_library(
    name = "system_network",
    hdrs = ["system_network/system_network_source.h"],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":source_common"],
)

cc_library(
    name = "process_cpu",
    hdrs = ["process_cpu/process_cpu_source.h"],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [":source_common"],
)

cc_library(
    name = "on_cpu_profile_backend",
    srcs = select({
        ":ebpf_enabled": ["on_cpu_profile/on_cpu_profile_backend_ebpf.cc"],
        "//conditions:default": [
            "on_cpu_profile/on_cpu_profile_backend_unavailable.cc",
        ],
    }),
    hdrs = ["on_cpu_profile/on_cpu_profile_backend.h"],
    defines = select({
        ":ebpf_enabled": ["ILLUMINATOR_HAVE_EBPF=1"],
        "//conditions:default": [],
    }),
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        "//src/core:common",
    ] + select({
        ":ebpf_enabled": [
            ":on_cpu_profile_skel",
            "//src/ebpf_common:loader",
            "//src/ebpf_common:stack_trace_util",
        ],
        "//conditions:default": [],
    }),
)

cc_library(
    name = "on_cpu_profile",
    hdrs = [
        "on_cpu_profile/on_cpu_profile_backend.h",
        "on_cpu_profile/on_cpu_profile_source.h",
    ],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = [
        ":on_cpu_profile_backend",
        ":source_common",
        "//src/ebpf_common:common_bpf_types",
    ],
)

cc_test(
    name = "on_cpu_profile_test",
    srcs = ["on_cpu_profile/on_cpu_profile_test.cc"],
    deps = [
        ":on_cpu_profile",
        "//src/core:testing",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "system_cpu_test",
    srcs = ["system_cpu/system_cpu_test.cc"],
    deps = [
        ":system_cpu",
        "//src/core:testing",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "system_memory_test",
    srcs = ["system_memory/system_memory_test.cc"],
    deps = [
        ":system_memory",
        "//src/core:testing",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "system_disk_test",
    srcs = ["system_disk/system_disk_test.cc"],
    deps = [
        ":system_disk",
        "//src/core:testing",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "system_network_test",
    srcs = ["system_network/system_network_test.cc"],
    deps = [
        ":system_network",
        "//src/core:testing",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "process_cpu_test",
    srcs = ["process_cpu/process_cpu_test.cc"],
    deps = [
        ":process_cpu",
        "//src/core:testing",
        "@googletest//:gtest_main",
    ],
)

# eBPF 资源生命周期的可选复用工具；不依赖通用插件协议。
cc_library(
    name = "ebpf_source_base",
    srcs = ["ebpf_source_base.cc"],
    hdrs = ["ebpf_source_base.h"],
    include_prefix = "collectors",
    strip_include_prefix = "",
    visibility = ["//visibility:public"],
    deps = ["//src/core:common", "//src/core:data", "//src/ebpf_common:loader", "//src/ebpf_common:common_bpf_types"],
)
