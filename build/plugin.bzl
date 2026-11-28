"""Build an ABI-only shared plugin with an explicit entry point."""

load("@rules_cc//cc:defs.bzl", "cc_binary")

def plugin_so(name, srcs, deps = [], visibility = None, **kwargs):
    """Expose //pkg:name and produce name.so; entry must have default visibility."""
    copts = kwargs.pop("copts", [])
    linkopts = kwargs.pop("linkopts", [])
    cc_binary(
        name = name + ".so",
        srcs = srcs,
        deps = deps,
        copts = copts + ["-fvisibility=hidden", "-fno-exceptions", "-fno-rtti"],
        linkopts = linkopts + select({
            "@platforms//os:linux": ["-Wl,--no-undefined"],
            "//conditions:default": [],
        }),
        linkshared = True,
        visibility = visibility or ["//visibility:public"],
        **kwargs
    )
    native.alias(
        name = name,
        actual = ":" + name + ".so",
        visibility = visibility or ["//visibility:public"],
    )
