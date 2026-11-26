#!/usr/bin/env bash
# 校验插件依赖边界：//src/plugins/* 只允许依赖 //src/abi（其余一律违规）。
#
# 依据：docs/architecture/06-engineering.md §2.1
# 在 CI lint/deps-policy job 中执行；本地也可直接运行。
set -uo pipefail

cd "$(dirname "$0")/.."

if ! command -v bazel >/dev/null 2>&1; then
  echo "check_plugin_deps: 需要 bazel 在 PATH 中" >&2
  exit 2
fi

# 收集插件目录下的所有可编译目标
mapfile -t targets < <(
  bazel query 'kind("cc_.*", //src/plugins/...)' --output=label 2>/dev/null | sort
)

if [ "${#targets[@]}" -eq 0 ]; then
  echo "check_plugin_deps: 未发现 //src/plugins/... 目标，跳过（一期尚未落地插件）"
  exit 0
fi

failed=0
for target in "${targets[@]}"; do
  # deps() 会包含外部仓库与工具链；只关心项目内部目标
  violations=$(
    bazel query "deps(${target}) intersect //src/... except //src/abi/... except //src/plugins/..." \
      --output=label 2>/dev/null | sort
  )
  if [ -n "${violations}" ]; then
    echo "DEP VIOLATION: ${target} 依赖了禁用的项目内目标："
    echo "${violations}" | sed 's/^/    /'
    failed=1
  fi
done

if [ "${failed}" -ne 0 ]; then
  echo
  echo "插件只允许依赖 //src/abi（见 docs/architecture/06-engineering.md §2.1）"
  exit 1
fi

echo "check_plugin_deps: ${#targets[@]} 个插件目标依赖边界校验通过"
