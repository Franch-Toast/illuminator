// ============================================================================
// FakeProcFs — 内存中的 /proc 替身
// ============================================================================
//
// 采集插件的单元测试不应读取测试机器真实 /proc，否则结果随负载、容器
// 限制和内核版本变化。FakeProcFs 允许测试把固定文本注册到路径：
//
//   FakeProcFs fs;
//   fs.SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpus);
//   auto source = std::make_shared<SystemCpuSource>(fs);
//
// ListDir 只返回显式注册的目录项；未注册的路径返回空内容/空列表，
// 与真实文件不存在时的行为一致。
// ============================================================================

#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/common/proc_fs.h"

namespace illuminator {
namespace testing {

class FakeProcFs final : public ProcFs {
public:
    void SetFile(std::string path, std::string content) {
        files_[std::move(path)] = std::move(content);
    }

    void SetDir(std::string path, std::vector<std::string> entries) {
        dirs_[std::move(path)] = std::move(entries);
    }

    void RemoveFile(const std::string& path) { files_.erase(path); }

    std::string ReadFile(const std::string& path) const override {
        auto it = files_.find(path);
        return it != files_.end() ? it->second : std::string();
    }

    std::vector<std::string> ListDir(const std::string& path) const override {
        auto it = dirs_.find(path);
        return it != dirs_.end() ? it->second : std::vector<std::string>();
    }

private:
    std::map<std::string, std::string> files_;
    std::map<std::string, std::vector<std::string>> dirs_;
};

}  // namespace testing
}  // namespace illuminator
