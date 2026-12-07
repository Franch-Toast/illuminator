# Transitional, non-hermetic target: pnpm downloads dependencies at execution
# time and Node/pnpm come from PATH. requires-network/no-sandbox are intentional.
# Follow-up: model the locked npm graph and Node/pnpm toolchains as Bazel inputs
# (e.g. rules_js), then remove network access and no-sandbox from this rule.
# Note:.agents/notes/implemented/process/2026-11-26-adr-003-frontend-build-and-packaging.md
genrule(
    name = "dist",
    srcs = glob(
        [
            "*.html",
            "src/**",
        ],
        allow_empty = False,
    ) + [
        "package.json",
        "pnpm-lock.yaml",
        "tsconfig.json",
        "vite.config.ts",
        "vitest.config.ts",
    ],
    outs = ["web_dist.tar"],
    cmd = "bash $(location scripts/build_web.sh) $(location package.json) $@",
    tags = [
        "no-sandbox",
        "requires-network",
    ],
    tools = ["scripts/build_web.sh"],
    visibility = ["//visibility:public"],
)

exports_files(
    ["src/tests/fixtures/ws-v2-hello.hex"],
    visibility = ["//src/server:__pkg__"],
)
