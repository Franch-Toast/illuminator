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
        "//src/pipelines:builtin",
        "//src/pipelines:infra",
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
        "$(location //src/pipelines/test:test_pipeline.so)",
        "$(location //src/pipelines/test:test_api1_plugin.so)",
        "$(location //src/pipelines/test:test_api3_pipeline.so)",
    ],
    data = [
        ":illuminator",
        "//:illuminator.yaml.example",
        "//src/pipelines/test:test_pipeline.so",
        "//src/pipelines/test:test_api1_plugin.so",
        "//src/pipelines/test:test_api3_pipeline.so",
    ],
)
