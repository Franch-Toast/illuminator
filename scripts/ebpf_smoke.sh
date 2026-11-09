#!/usr/bin/env bash
# ============================================================================
# eBPF on-CPU 特权冒烟测试
# ============================================================================
#
# 托管 CI 不运行本脚本：真实 attach 需要 root 或 CAP_BPF/CAP_PERFMON。
# 在具备权限的 Linux 主机或容器中运行：
#
#   sudo scripts/ebpf_smoke.sh
#
# 可选环境变量：
#   DURATION   采样秒数（默认 5）
#   SAMPLE_HZ  采样频率（默认 49）
#   KEEP_OUTPUT=1 保留输出文件
# ============================================================================
set -euo pipefail

DURATION="${DURATION:-5}"
SAMPLE_HZ="${SAMPLE_HZ:-49}"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="$(mktemp -d /tmp/illuminator-ebpf-smoke.XXXXXX)"
OUTPUT="$OUT_DIR/on_cpu.folded"
SPINNER_PID=""

log()  { printf '[ebpf-smoke] %s\n' "$*"; }
fail() { printf '[ebpf-smoke] ERROR: %s\n' "$*" >&2; exit 1; }

cleanup() {
    if [[ -n "$SPINNER_PID" ]] && kill -0 "$SPINNER_PID" 2>/dev/null; then
        kill "$SPINNER_PID" 2>/dev/null || true
        wait "$SPINNER_PID" 2>/dev/null || true
    fi
    if [[ "${KEEP_OUTPUT:-0}" == "1" ]]; then
        log "输出保留在 $OUT_DIR"
    else
        rm -rf "$OUT_DIR"
    fi
}
trap cleanup EXIT

# ---- 1. 权限 ---------------------------------------------------------------
have_cap() {
    local bit="$1" cap_eff
    cap_eff="$(awk '/^CapEff:/ {print $2}' /proc/self/status 2>/dev/null || true)"
    [[ -n "$cap_eff" ]] || return 1
    # CapEff 是十六进制位图；CAP_PERFMON=38, CAP_BPF=39。
    python3 - "$cap_eff" "$bit" <<'PY'
import sys
mask = int(sys.argv[1], 16)
sys.exit(0 if mask & (1 << int(sys.argv[2])) else 1)
PY
}

if [[ "$(id -u)" -ne 0 ]] && ! { have_cap 38 && have_cap 39; }; then
    fail "需要 root 或同时具备 CAP_PERFMON(38) + CAP_BPF(39)"
fi

# ---- 2. 内核能力 -----------------------------------------------------------
[[ "$(uname -s)" == "Linux" ]] || fail "仅支持 Linux"
[[ -r /sys/kernel/btf/vmlinux ]] || fail "缺少 BTF：/sys/kernel/btf/vmlinux"
command -v bpftool >/dev/null 2>&1 || fail "找不到 bpftool（生成 skeleton 需要）"
command -v clang >/dev/null 2>&1 || fail "找不到 clang（编译 BPF 程序需要）"

PARANOID="$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo 99)"
log "perf_event_paranoid=$PARANOID"
if [[ "$(id -u)" -ne 0 && "$PARANOID" -gt 2 ]]; then
    fail "非 root 运行要求 kernel.perf_event_paranoid <= 2"
fi
if [[ -r /proc/sys/kernel/unprivileged_bpf_disabled ]]; then
    log "unprivileged_bpf_disabled=$(cat /proc/sys/kernel/unprivileged_bpf_disabled)"
fi

# ---- 3. 构建 ---------------------------------------------------------------
cd "$REPO_ROOT"
log "构建 CLI（--config=ebpf）..."
bazel build //src/cli:illuminator --config=ebpf
CLI="$REPO_ROOT/bazel-bin/src/cli/illuminator"
[[ -x "$CLI" ]] || fail "构建产物不存在：$CLI"

# ---- 4. 目标进程 -----------------------------------------------------------
log "启动 CPU 自旋进程..."
python3 -c 'while True: pass' &
SPINNER_PID=$!
sleep 0.5
kill -0 "$SPINNER_PID" 2>/dev/null || fail "自旋进程启动失败"
log "目标 PID=$SPINNER_PID，采样 ${DURATION}s @ ${SAMPLE_HZ}Hz"

# ---- 5. 运行 ---------------------------------------------------------------
set +e
"$CLI" profile --pid "$SPINNER_PID" --duration "$DURATION" \
    --sample-hz "$SAMPLE_HZ" --output "$OUTPUT"
STATUS=$?
set -e
[[ "$STATUS" -eq 0 ]] || fail "profile 退出码 $STATUS"

[[ -s "$OUTPUT" ]] || fail "折叠栈输出为空：$OUTPUT"
grep -q ';' "$OUTPUT" || fail "输出中没有栈分隔符 ';'"
grep -Eq '[[:space:]][0-9]+$' "$OUTPUT" || fail "输出中没有计数列"

SAMPLES="$(awk '{s += $NF} END {print s + 0}' "$OUTPUT")"
[[ "$SAMPLES" -gt 0 ]] || fail "采样计数为 0"
LINES="$(wc -l < "$OUTPUT" | tr -d ' ')"

log "OK：$LINES 条折叠栈，总计数 $SAMPLES"
log "示例："
head -n 5 "$OUTPUT" | sed 's/^/    /'

# ---- 6. 清理验证 -----------------------------------------------------------
kill "$SPINNER_PID" 2>/dev/null || true
wait "$SPINNER_PID" 2>/dev/null || true
SPINNER_PID=""
log "目标进程退出后 CLI 已停止，冒烟通过"
