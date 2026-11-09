// ============================================================================
// ProcFs — 可注入的 /proc 访问抽象 + 纯文本解析函数
// ============================================================================
//
// 采集插件通过 ProcFs 读取 /proc、/sys 文本；生产环境使用 RealProcFs，
// 单元测试使用 FakeProcFs（把固定样例映射到路径），从而不依赖运行测试的
// 机器状态，也不需要 root。
//
// 所有解析函数都是纯函数：输入文本，输出结构化数据；文件读取失败返回空/
// 零值，不抛异常。文本样例见 core/testing/fixtures.h。
// ============================================================================

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dirent.h>

#include "core/common/proc_reader.h"

namespace illuminator {

// ---- /proc/meminfo（单位 kB，保留原始键名） ----
struct MemInfoSnapshot {
    std::unordered_map<std::string, uint64_t> fields_kb;

    uint64_t Get(const std::string& key) const {
        auto it = fields_kb.find(key);
        return it != fields_kb.end() ? it->second : 0;
    }
};

// ---- /proc/diskstats ----
struct DiskStatEntry {
    std::string device;
    uint64_t reads_completed = 0;
    uint64_t sectors_read = 0;
    uint64_t reads_ms = 0;
    uint64_t writes_completed = 0;
    uint64_t sectors_written = 0;
    uint64_t writes_ms = 0;
    uint64_t in_flight = 0;
    uint64_t io_ms = 0;
    uint64_t weighted_io_ms = 0;
};

// ---- /proc/net/dev ----
struct NetDevEntry {
    std::string interface;
    uint64_t rx_bytes = 0, rx_packets = 0, rx_errs = 0, rx_drop = 0;
    uint64_t rx_fifo = 0, rx_frame = 0, rx_compressed = 0, rx_multicast = 0;
    uint64_t tx_bytes = 0, tx_packets = 0, tx_errs = 0, tx_drop = 0;
    uint64_t tx_fifo = 0, tx_colls = 0, tx_carrier = 0, tx_compressed = 0;
};

// ---- 文本解析函数 ----
proc::CpuSnapshot ParseCpuSnapshotText(const std::string& text);
bool ParseProcStatText(const std::string& text, proc::ProcessStat& out);
MemInfoSnapshot ParseMemInfoText(const std::string& text);
std::vector<DiskStatEntry> ParseDiskStatsText(const std::string& text);
std::vector<NetDevEntry> ParseNetDevText(const std::string& text);
proc::LoadAvg ParseLoadAvgText(const std::string& text);

// ---- ProcFs 抽象 ----
class ProcFs {
public:
    virtual ~ProcFs() = default;
    // 读取整个文件；不存在/无权限返回空字符串。
    virtual std::string ReadFile(const std::string& path) const = 0;
    // 列出目录下的条目名（不递归）；失败返回空列表。
    virtual std::vector<std::string> ListDir(const std::string& path) const = 0;
};

// 真实 /proc 访问。
class RealProcFs final : public ProcFs {
public:
    std::string ReadFile(const std::string& path) const override {
        std::ifstream file(path);
        if (!file.is_open()) return {};
        return std::string((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    }

    std::vector<std::string> ListDir(const std::string& path) const override {
        std::vector<std::string> entries;
        DIR* dir = opendir(path.c_str());
        if (!dir) return entries;
        while (auto* entry = readdir(dir)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            entries.push_back(std::move(name));
        }
        closedir(dir);
        return entries;
    }
};

inline std::shared_ptr<ProcFs> CreateRealProcFs() {
    return std::make_shared<RealProcFs>();
}

// ---- 解析实现 ----

inline proc::CpuSnapshot ParseCpuSnapshotText(const std::string& text) {
    proc::CpuSnapshot snap;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.compare(0, 3, "cpu") == 0 &&
            (line.size() > 3 && (line[3] == ' ' || (line[3] >= '0' && line[3] <= '9')))) {
            proc::CoreJiffies j;
            std::istringstream iss(line);
            iss >> j.name >> j.user >> j.nice >> j.system >> j.idle >>
                j.iowait >> j.irq >> j.softirq >> j.steal;
            snap.cores.push_back(std::move(j));
        } else if (line.compare(0, 5, "ctxt ") == 0) {
            std::istringstream iss(line.substr(5));
            iss >> snap.ctxt;
        } else if (line.compare(0, 5, "intr ") == 0) {
            std::istringstream iss(line.substr(5));
            iss >> snap.intr;
        } else if (line.compare(0, 14, "procs_running ") == 0) {
            std::istringstream iss(line.substr(14));
            iss >> snap.procs_running;
        } else if (line.compare(0, 14, "procs_blocked ") == 0) {
            std::istringstream iss(line.substr(14));
            iss >> snap.procs_blocked;
        }
    }
    return snap;
}

inline bool ParseProcStatText(const std::string& text, proc::ProcessStat& out) {
    auto open = text.find('(');
    auto close = text.rfind(')');
    if (open == std::string::npos || close == std::string::npos) return false;
    out.comm = text.substr(open + 1, close - open - 1);
    std::istringstream head(text.substr(0, open));
    head >> out.pid;

    std::istringstream iss(text.substr(close + 2));
    std::string state_str;
    int64_t ppid, pgrp, session, tty_nr, tpgid;
    uint64_t flags, minflt, cminflt, majflt, cmajflt;
    uint64_t cutime, cstime;
    int64_t priority, nice_val, itrealvalue;
    if (!(iss >> state_str >> ppid >> pgrp >> session >> tty_nr >> tpgid >>
          flags >> minflt >> cminflt >> majflt >> cmajflt >> out.utime >>
          out.stime >> cutime >> cstime >> priority >> nice_val >>
          out.num_threads >> itrealvalue >> out.starttime >> out.vsize >>
          out.rss_pages)) {
        return false;
    }
    if (!state_str.empty()) out.state = state_str[0];
    return true;
}

inline MemInfoSnapshot ParseMemInfoText(const std::string& text) {
    MemInfoSnapshot snapshot;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::istringstream iss(line.substr(colon + 1));
        uint64_t value = 0;
        iss >> value;
        snapshot.fields_kb[key] = value;
    }
    return snapshot;
}

inline std::vector<DiskStatEntry> ParseDiskStatsText(const std::string& text) {
    std::vector<DiskStatEntry> entries;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        std::istringstream iss(line);
        int major = 0, minor = 0;
        uint64_t reads_merged = 0, writes_merged = 0;
        DiskStatEntry e;
        // /proc/diskstats 的列顺序：reads, reads_merged, sectors_read,
        // ms_reading, writes, writes_merged, sectors_written, ms_writing,
        // ios_in_progress, ms_io, weighted_ms_io。合并列不参与指标，但必须
        // 读取以保持后续列对齐。
        if (!(iss >> major >> minor >> e.device >> e.reads_completed >>
              reads_merged >> e.sectors_read >> e.reads_ms >>
              e.writes_completed >> writes_merged >> e.sectors_written >>
              e.writes_ms >> e.in_flight >> e.io_ms >> e.weighted_io_ms)) {
            continue;
        }
        entries.push_back(std::move(e));
    }
    return entries;
}

inline std::vector<NetDevEntry> ParseNetDevText(const std::string& text) {
    std::vector<NetDevEntry> entries;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        NetDevEntry e;
        std::istringstream name_stream(line.substr(0, colon));
        if (!(name_stream >> e.interface)) continue;
        std::istringstream iss(line.substr(colon + 1));
        if (!(iss >> e.rx_bytes >> e.rx_packets >> e.rx_errs >> e.rx_drop >>
              e.rx_fifo >> e.rx_frame >> e.rx_compressed >> e.rx_multicast >>
              e.tx_bytes >> e.tx_packets >> e.tx_errs >> e.tx_drop >>
              e.tx_fifo >> e.tx_colls >> e.tx_carrier >> e.tx_compressed)) {
            continue;
        }
        entries.push_back(std::move(e));
    }
    return entries;
}

inline proc::LoadAvg ParseLoadAvgText(const std::string& text) {
    proc::LoadAvg load;
    std::istringstream iss(text);
    iss >> load.load1 >> load.load5 >> load.load15;
    return load;
}

}  // namespace illuminator
