// 默认构建的 on-CPU 后端：不链接 libbpf，也不 attach 任何探针。
// 返回明确的 kUnavailable，而不是静默输出空数据。

#include "plugin/sources/on_cpu_profile/on_cpu_profile_backend.h"

namespace illuminator {
namespace {

class UnavailableOnCpuProfileBackend final : public OnCpuProfileBackend {
public:
    Status CheckSupport() const override {
        return Status::Error(
            StatusCode::kUnavailable,
            "on_cpu_profile: eBPF support is not built; rebuild with "
            "--config=ebpf and run with CAP_BPF/CAP_PERFMON or root");
    }
    Status Start(const OnCpuProfileConfig&) override {
        return CheckSupport();
    }
    Status Pause() override { return Status::Ok(); }
    Status Resume() override { return Status::Ok(); }
    Status Stop() override { return Status::Ok(); }
    Status Snapshot(std::vector<OnCpuStackCount>*) override {
        return CheckSupport();
    }
};

}  // namespace

std::shared_ptr<OnCpuProfileBackend> CreateDefaultOnCpuProfileBackend() {
    return std::make_shared<UnavailableOnCpuProfileBackend>();
}

}  // namespace illuminator
