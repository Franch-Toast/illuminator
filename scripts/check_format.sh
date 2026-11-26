#!/usr/bin/env bash
# C++ 与前端源码格式检查（只检查，不修改）。
# 找不到 clang-format 时给出告警并以 0 退出，避免本地环境缺失阻断 CI 的其他 job。
set -uo pipefail

cd "$(dirname "$0")/.."

if ! command -v clang-format >/dev/null 2>&1; then
  echo "check_format: 未安装 clang-format，跳过 C++ 格式检查" >&2
  exit 0
fi

mapfile -t files < <(
  find src \( -name '*.h' -o -name '*.cc' -o -name '*.hpp' \) -type f | sort
)

if [ "${#files[@]}" -eq 0 ]; then
  echo "check_format: 未找到 C++ 源文件"
  exit 0
fi

if ! clang-format --dry-run --Werror "${files[@]}" 2>/tmp/clang-format.$$.log; then
  echo "check_format: 以下文件不符合 .clang-format："
  sed -n 's/^\(.*\):[0-9]*:[0-9]*: error:.*/\1/p' "/tmp/clang-format.$$.log" | sort -u
  rm -f "/tmp/clang-format.$$.log"
  exit 1
fi
rm -f "/tmp/clang-format.$$.log"

echo "check_format: ${#files[@]} 个源文件格式检查通过"
