#!/usr/bin/env bash
# C++ 源码格式检查（只检查，不修改）；本地可显式允许缺少工具。
set -euo pipefail

allow_missing=0
case "${1:-}" in
  --allow-missing-tool) allow_missing=1; shift ;;
esac
if [ "$#" -ne 0 ]; then
  echo "usage: $0 [--allow-missing-tool]" >&2
  exit 2
fi

cd "$(dirname "$0")/.."

formatter=${CLANG_FORMAT:-clang-format}
if ! command -v "$formatter" >/dev/null 2>&1; then
  if [ "$allow_missing" -eq 1 ]; then
    echo "check_format: 未安装 $formatter，按 --allow-missing-tool 跳过" >&2
    exit 0
  fi
  echo "check_format: 未安装 $formatter；请安装工具，本地可显式使用 --allow-missing-tool" >&2
  exit 1
fi

mapfile -t files < <(
  find src \( -name '*.h' -o -name '*.cc' -o -name '*.hpp' \) -type f | sort
)

if [ "${#files[@]}" -eq 0 ]; then
  echo "check_format: 未找到 C++ 源文件"
  exit 0
fi

format_log=$(mktemp)
trap 'rm -f "$format_log"' EXIT
if ! "$formatter" --dry-run --Werror "${files[@]}" 2>"$format_log"; then
  echo "check_format: 以下文件不符合 .clang-format："
  cat "$format_log" >&2
  exit 1
fi

echo "check_format: ${#files[@]} 个源文件格式检查通过"
