genrule(
    name = "dist",
    srcs = glob([
        "src/**",
        "index.html",
        "package.json",
        "pnpm-lock.yaml",
        "tsconfig.json",
        "vite.config.ts",
    ], allow_empty = False),
    outs = ["web_dist.tar"],
    cmd = "bash $(location scripts/build_web.sh) $(location package.json) $@",
    tags = ["no-sandbox", "requires-network"],
    tools = ["scripts/build_web.sh"],
    visibility = ["//visibility:public"],
)
