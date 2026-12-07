exports_files(["illuminator.yaml.example"])

# Sanitizer builds must not pass -Wl,--no-undefined to plugin .so targets:
# the ASan/TSan runtime references symbols supplied by the host executable.
config_setting(
    name = "linux",
    constraint_values = ["@platforms//os:linux"],
    visibility = ["//visibility:public"],
)

config_setting(
    name = "il_san_linux",
    constraint_values = ["@platforms//os:linux"],
    values = {"define": "il_san=1"},
    visibility = ["//visibility:public"],
)
