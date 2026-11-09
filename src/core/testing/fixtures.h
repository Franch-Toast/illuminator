// ============================================================================
// fixtures.h — /proc 文本样例，供采集插件做确定性单元测试
// ============================================================================
//
// 插件解析逻辑通过 ProcFs 读取文本。测试注入 FakeProcFs 并返回这里的
// 固定样例，从而不依赖运行测试的机器状态。样例格式与 Linux procfs
// man page 一致，注释说明每列含义，便于新增插件复用。
//
// 约定：
//   - 所有字符串以换行结尾；
//   - jiffies / 计数为十进制；
//   - 进程样例的 starttime 用于构造稳定身份测试。
// ============================================================================

#pragma once

#include <string>

namespace illuminator {
namespace testing {
namespace fixtures {

// /proc/stat 样例：2 个逻辑 CPU + 汇总行。
// 每列：user nice system idle iowait irq softirq steal guest guest_nice
inline const char* kProcStatTwoCpus =
    "cpu  1000 10 500 8000 50 20 5 0 0 0\n"
    "cpu0 500 5 250 4000 25 10 3 0 0 0\n"
    "cpu1 500 5 250 4000 25 10 2 0 0 0\n"
    "intr 123456 0 0 0\n"
    "ctxt 789012\n"
    "btime 1700000000\n"
    "processes 4242\n"
    "procs_running 2\n"
    "procs_blocked 0\n";

// 同一份 /proc/stat 在 1 秒后的样例：idle 增加，便于验证增量计算。
inline const char* kProcStatTwoCpusLater =
    "cpu  1100 10 550 8600 55 20 5 0 0 0\n"
    "cpu0 550 5 275 4300 27 10 3 0 0 0\n"
    "cpu1 550 5 275 4300 28 10 2 0 0 0\n"
    "intr 123999 0 0 0\n"
    "ctxt 799999\n"
    "btime 1700000000\n"
    "processes 4250\n"
    "procs_running 1\n"
    "procs_blocked 0\n";

// /proc/meminfo 样例（单位 kB）。
inline const char* kProcMeminfo =
    "MemTotal:        8000000 kB\n"
    "MemFree:         1200000 kB\n"
    "MemAvailable:    3200000 kB\n"
    "Buffers:          100000 kB\n"
    "Cached:          1500000 kB\n"
    "SwapCached:        20000 kB\n"
    "SwapTotal:       2000000 kB\n"
    "SwapFree:        1800000 kB\n"
    "Dirty:              4096 kB\n"
    "Writeback:             0 kB\n"
    "Slab:             300000 kB\n"
    "SReclaimable:     200000 kB\n"
    "SUnreclaim:       100000 kB\n";

// /proc/diskstats 样例。
// 列：major minor name reads_completed reads_merged sectors_read
//     ms_reading writes_completed writes_merged sectors_written ms_writing
//     ios_in_progress ms_io weighted_ms_io ...
inline const char* kProcDiskstats =
    "   8       0 sda 1000 20 40000 500 2000 30 80000 900 2 1200 1400 0 0 0 0\n"
    "   8       1 sda1 900 10 36000 450 1900 20 76000 850 1 1100 1300 0 0 0 0\n"
    " 259       0 nvme0n1 5000 0 200000 300 6000 0 240000 700 0 900 1000 0 0 0 0\n";

// /proc/net/dev 样例。
// 每行：iface: rx_bytes rx_packets rx_errs rx_drop rx_fifo rx_frame
//               rx_compressed rx_multicast tx_bytes tx_packets tx_errs
//               tx_drop tx_fifo tx_colls tx_carrier tx_compressed
inline const char* kProcNetDev =
    "Inter-|   Receive                                                |  Transmit\n"
    " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
    "    lo: 1000000 10000 0 0 0 0 0 0 1000000 10000 0 0 0 0 0 0\n"
    "  eth0: 5000000 50000 2 10 0 0 0 0 3000000 40000 1 3 0 0 0 0\n"
    " wlan0: 2000000 20000 5 20 0 0 0 0 1000000 15000 4 8 0 0 0 0\n";

// /proc/<pid>/stat 样例。
// 列（节选）：pid (comm) state ppid pgrp session tty_nr tpgid flags minflt
//             cminflt majflt cmajflt utime stime cutime cstime priority nice
//             num_threads itrealvalue starttime vsize rss ...
//
// 注意 comm 可以包含空格和括号，解析必须取最后一对括号。
inline const char* kProcPidStat =
    "4242 (my worker) S 1 4242 4242 0 -1 4194560 1000 0 20 0 120 30 0 0 20 0 8 0 987654 123456789 4096 18446744073709551615\n";

// 同一进程稍后的 /proc/<pid>/stat：utime/stime 增加 40/10 jiffies。
inline const char* kProcPidStatLater =
    "4242 (my worker) S 1 4242 4242 0 -1 4194560 1200 0 20 0 160 40 0 0 20 0 8 0 987654 123456789 4096 18446744073709551615\n";

// /proc/<pid>/status 样例（VmRSS 等）。
inline const char* kProcPidStatus =
    "Name:\tmy worker\n"
    "State:\tS (sleeping)\n"
    "Tgid:\t4242\n"
    "Pid:\t4242\n"
    "PPid:\t1\n"
    "Threads:\t8\n"
    "VmPeak:\t  123456 kB\n"
    "VmSize:\t  120000 kB\n"
    "VmRSS:\t    4096 kB\n"
    "RssAnon:\t    3000 kB\n"
    "RssFile:\t    1096 kB\n";

// /proc/<pid>/comm 样例（带换行，读取后应 trim）。
inline const char* kProcPidComm = "my worker\n";

// 进程 starttime 字段样例，用于构造稳定身份（pid + starttime）。
inline constexpr unsigned long long kProcPidStartTime = 987654ULL;

}  // namespace fixtures
}  // namespace testing
}  // namespace illuminator
