// ============================================================================
// OnCpuProfileBackend — on-CPU 采样的平台后端抽象
// ============================================================================
//
// 为什么需要抽象：
//   - 真实实现依赖生成的 BPF skeleton 与 root/CAP_BPF，默认构建不应链接
//     libbpf，也不能让普通 CI 因缺少 bpftool 而失败；
//   - 单元测试需要可注入的快照，不 attach 任何探针；
//   - Source 只负责配置校验、计数差分和 DataBatch 组装，后端只负责
//     “从内核拿累计栈计数”。
//
// 数据语义：
//   Snapshot() 返回的是累计计数（不是区间增量）。Source 保存上一轮快照
//   并计算差值，因此并发采样期间不会出现“读后清空”造成的计数丢失。
//
// 地址顺序：
//   kernel_addresses/user_addresses 保持 BPF stack map 的原始顺序：
//   第 0 帧是叶子（leaf），最后一帧是根（root）。Source 在构造
//   StackSample 时反转为 DataBatch 约定的 root→leaf。
// ============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/common/status.h"

namespace illuminator {

struct OnCpuProfileConfig {
    uint32_t sample_hz = 49;            // 1..999
    std::vector<uint32_t> target_pids;  // 至少 target_pids/target_names 之一
    std::vector<std::string> target_names;  // comm（15 字符内）
    uint32_t stack_depth = 127;             // <= MAX_STACK_DEPTH
    bool user_stacks = true;
    bool kernel_stacks = true;
    uint32_t stack_map_entries = 16384;
    uint32_t count_map_entries = 16384;
};

// 一条聚合栈的累计计数。
struct OnCpuStackCount {
    uint32_t pid = 0;
    uint32_t tid = 0;
    std::string comm;
    int32_t kernel_stack_id = -1;
    int32_t user_stack_id = -1;
    std::vector<uint64_t> kernel_addresses;  // leaf → root
    std::vector<uint64_t> user_addresses;    // leaf → root
    uint64_t count = 0;                      // 累计采样数
};

class OnCpuProfileBackend {
   public:
    virtual ~OnCpuProfileBackend() = default;

    // Linux/BTF/权限检查；不满足时返回 kUnavailable/kPermissionDenied。
    virtual Status CheckSupport() const = 0;

    // 打开/加载 skeleton、写入过滤条件、创建（但暂不启用）perf 事件。
    virtual Status Start(const OnCpuProfileConfig& config) = 0;

    // 暂停/恢复采样（关闭 gate + disable perf 事件）。
    virtual Status Pause() = 0;
    virtual Status Resume() = 0;

    // 停止采样并释放所有 fd/skeleton。
    virtual Status Stop() = 0;

    // 读取当前累计计数快照。
    virtual Status Snapshot(std::vector<OnCpuStackCount>* out) = 0;
};

// 默认工厂：默认构建返回“eBPF 未编译”的不可用后端；
// --config=ebpf 时返回真实 libbpf 后端。
std::shared_ptr<OnCpuProfileBackend> CreateDefaultOnCpuProfileBackend();

}  // namespace illuminator
