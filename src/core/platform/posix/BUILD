load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "posix",
    srcs = [
        "posix_clock.cc",
        "posix_reactor.cc",
        "posix_timer_fd.cc",
    ],
    hdrs = [
        "posix_clock.h",
        "posix_reactor.h",
        "posix_timer_fd.h",
    ],
    target_compatible_with = ["@platforms//os:linux"],
    visibility = [
        "//src/core:__subpackages__",
        "//src/runtime:__pkg__",
    ],
    deps = ["//src/core"],
)
