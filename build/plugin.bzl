"""Build an ABI-only shared plugin with an explicit entry point."""

load("@rules_cc//cc:defs.bzl", "cc_binary")

def plugin_so(name, srcs, deps = [], visibility = None, **kwargs):
    """Expose //pkg:name and produce name.so; entry must have default visibility.

    Args:
      name: target base name; the macro creates name.so and an alias name.
      srcs: C sources and headers for the plugin.
      deps: dependencies, normally only //src/abi:il_plugin.
      visibility: visibility for both the .so and the alias.
      **kwargs: forwarded to cc_binary (copts, linkopts, ...).
    """
    copts = kwargs.pop("copts", [])
    linkopts = kwargs.pop("linkopts", [])
    cc_binary(
        name = name + ".so",
        srcs = srcs,
        deps = deps,
        copts = copts + ["-fvisibility=hidden", "-fno-exceptions", "-fno-rtti"],
        linkopts = linkopts + select({
            # Sanitizer runtimes resolve their report symbols in the host
            # executable, so a linkshared plugin cannot satisfy --no-undefined.
            # Note:.agents/notes/implemented/process/2026-12-07-ci-bazel-pin-and-plugin-tooling.md
            "//:il_san_linux": [],
            "//:linux": ["-Wl,--no-undefined"],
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
