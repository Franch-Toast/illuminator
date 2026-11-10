load("@rules_cc//cc:defs.bzl", "cc_binary")

cc_binary(
    name = "illuminator",
    srcs = ["main.cc"],
    linkopts = ["-pthread"],
    deps = [
        "//src/core:common",
        "//src/core:engine",
        "//src/core:version",
        "//src/core:yaml_config",
        "//src/modules:builtin",
        "//src/modules:infra",
        "//src/outputs:recording_sink",
        "//src/storage:sqlite_backend",
    ],
)

sh_test(
    name = "smoke_test",
    srcs = ["smoke_test.sh"],
    args = [
        "$(location :illuminator)",
        "$(location //:illuminator.yaml.example)",
        "$(location //src/modules/test:test_module.so)",
        "$(location //src/modules/test:test_api1_plugin.so)",
    ],
    data = [
        ":illuminator",
        "//:illuminator.yaml.example",
        "//src/modules/test:test_module.so",
        "//src/modules/test:test_api1_plugin.so",
    ],
)
