#!/usr/bin/env bash
# 检查生产目标的传递依赖。集成测试和发布接口有各自的 Bazel 目标。
set -euo pipefail
cd "$(dirname "$0")/.."

check() {
  local label=$1 denied=$2 violations
  violations=$(bazel query "deps($label) intersect ($denied)" --output=label)
  if [[ -n "$violations" ]]; then
    printf 'DEP VIOLATION: %s\n%s\n' "$label" "$violations" >&2
    return 1
  fi
}

check '//src/control:control' '//src/... except //src/control/...'
check '//src/runtime:runtime' '//src/cli/... + //src/server/...'
check '//src/server:server' '//src/cli/... + //src/runtime:runtime + //src/plugin:plugin'
echo 'check_architecture_deps: 控制面、运行时和传输层依赖通过'
