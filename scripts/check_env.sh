#!/usr/bin/env bash
# Core host requirements. eBPF compilation/loading is an optional SDK capability.
set -uo pipefail
failures=0
check() {
    if command -v "$1" >/dev/null 2>&1; then
        printf 'OK   %s\n' "$1"
    else
        printf 'FAIL %s (%s)\n' "$1" "$2"
        failures=$((failures + 1))
    fi
}
mode=${1:---all}
case "$mode" in
    --build|--runtime|--all) ;;
    *) printf 'Usage: %s [--build|--runtime|--all]\n' "$0"; exit 2 ;;
esac
if [[ $(uname -s) != Linux ]]; then
    echo 'FAIL Linux is required by EventLoop (epoll/eventfd/timerfd)'
    failures=$((failures + 1))
fi
if [[ "$mode" != --runtime ]]; then
    check bazel 'Bazel 7.6.1 or Bazelisk'
    check g++ 'C++17 compiler'
    check python3 'CLI smoke tests'
    if command -v g++ >/dev/null 2>&1; then
        if ! printf '#include <optional>\n#include <string_view>\nint main() { std::optional<int> v{1}; return v.value_or(0); }\n' | g++ -std=c++17 -x c++ - -o /dev/null; then
            echo 'FAIL g++ does not support C++17'
            failures=$((failures + 1))
        else
            echo 'OK   C++17'
        fi
        for header in sqlite3.h bpf/bpf.h; do
            if printf '#include <%s>\n' "$header" | g++ -x c++ -fsyntax-only - >/dev/null 2>&1; then
                printf 'OK   %s\n' "$header"
            else
                printf 'FAIL %s (install libsqlite3-dev / libbpf-dev)\n' "$header"
                failures=$((failures + 1))
            fi
        done
    fi
    echo 'Optional eBPF development: clang, bpftool, libbpf-dev, libelf-dev, zlib1g-dev.'
    if [[ -r /sys/kernel/btf/vmlinux ]]; then
        echo 'OK   BTF (/sys/kernel/btf/vmlinux)'
    else
        echo 'WARN BTF missing; eBPF runtime unavailable'
    fi
    if command -v bpftool >/dev/null 2>&1; then
        echo 'OK   bpftool'
    else
        echo 'WARN bpftool missing; --config=ebpf build unavailable'
    fi
fi
if [[ -r /proc/sys/kernel/perf_event_paranoid ]]; then
    paranoid=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo 99)
    echo "INFO perf_event_paranoid=$paranoid (eBPF needs root/CAP_PERFMON)"
fi
if [[ "$mode" != --build ]]; then
    if command -v ldconfig >/dev/null 2>&1 && ldconfig -p 2>/dev/null | grep 'libsqlite3.so' >/dev/null; then
        echo 'OK   SQLite runtime'
    else
        echo 'FAIL SQLite runtime (install libsqlite3-0)'
        failures=$((failures + 1))
    fi
    echo 'Core demo runs without root or network ports.'
fi
exit "$((failures > 0))"
