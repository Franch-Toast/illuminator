// ============================================================================
// on-CPU 采样的真实 eBPF 后端（--config=ebpf 构建）
// ============================================================================
//
// 只在启用 upstream 定义 ILLUMINATOR_HAVE_EBPF / --config=ebpf 时参与构建，
// 依赖 bpftool 生成的 on_cpu_profile.skel.h 与 libbpf。

#include "collectors/on_cpu_profile/on_cpu_profile_backend.h"

#if defined(ILLUMINATOR_HAVE_EBPF)

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <string>
#include <vector>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "ebpf_common/include/bpf_compat.h"

#include "core/common/logging.h"
#include "ebpf_common/include/event_types.h"
#include "ebpf_common/loader/stack_trace_util.h"
#include "on_cpu_profile.skel.h"

namespace illuminator {
namespace {

constexpr uint32_t kCfgUserStacks = 1u << 0;
constexpr uint32_t kCfgKernelStacks = 1u << 1;

long PerfEventOpen(struct perf_event_attr* attr, pid_t pid) {
#if defined(SYS_perf_event_open)
    return syscall(SYS_perf_event_open, attr, pid, -1, -1, 0);
#else
    (void)attr;
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

std::string ReadComm(pid_t pid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/comm");
    std::string comm;
    std::getline(file, comm);
    if (!comm.empty() && comm.back() == '\n')
        comm.pop_back();
    return comm;
}

std::vector<uint32_t> ResolveNames(const std::vector<std::string>& names) {
    std::vector<uint32_t> pids;
    if (names.empty())
        return pids;
    DIR* dir = opendir("/proc");
    if (!dir)
        return pids;
    while (auto* entry = readdir(dir)) {
        char* end = nullptr;
        const long pid = std::strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || pid <= 0)
            continue;
        const std::string comm = ReadComm(static_cast<pid_t>(pid));
        for (const auto& name : names) {
            if (comm == name) {
                pids.push_back(static_cast<uint32_t>(pid));
                break;
            }
        }
    }
    closedir(dir);
    return pids;
}

void WriteFilterMap(int fd, const std::vector<uint32_t>& ids) {
    const uint8_t one = 1;
    for (uint32_t id : ids)
        bpf_map_update_elem(fd, &id, &one, BPF_ANY);
}

void WriteNameMap(int fd, const std::vector<std::string>& names) {
    const uint8_t one = 1;
    for (const auto& name : names) {
        char key[TASK_COMM_LEN] = {};
        std::memcpy(key, name.c_str(), std::min(name.size(), sizeof(key) - 1));
        bpf_map_update_elem(fd, key, &one, BPF_ANY);
    }
}

class EbpfOnCpuProfileBackend final : public OnCpuProfileBackend {
   public:
    ~EbpfOnCpuProfileBackend() override { Stop(); }

    Status CheckSupport() const override {
        struct stat st = {};
        if (::stat("/sys/kernel/btf/vmlinux", &st) != 0) {
            return Status::Error(StatusCode::kUnavailable,
                                 "on_cpu_profile: kernel BTF not available "
                                 "(/sys/kernel/btf/vmlinux)");
        }
        if (geteuid() != 0) {
            int paranoid = 3;
            std::ifstream file("/proc/sys/kernel/perf_event_paranoid");
            if (file)
                file >> paranoid;
            if (paranoid > 2) {
                return Status::Error(
                    StatusCode::kPermissionDenied,
                    "on_cpu_profile: perf_event_paranoid=" +
                        std::to_string(paranoid) +
                        "; set <=1 or grant CAP_PERFMON/CAP_BPF");
            }
            if (access("/sys/fs/bpf", W_OK) != 0) {
                return Status::Error(
                    StatusCode::kPermissionDenied,
                    "on_cpu_profile: requires CAP_BPF (root or capabilities)");
            }
        }
        return Status::Ok();
    }

    Status Start(const OnCpuProfileConfig& config) override {
        Status support = CheckSupport();
        if (!support.ok())
            return support;
        Stop();

        skel_ = on_cpu_profile_bpf__open();
        if (!skel_) {
            return Status::Error(StatusCode::kInternal,
                                 "on_cpu_profile: skeleton open failed");
        }
        if (config.stack_map_entries > 0) {
            bpf_map__set_max_entries(skel_->maps.stacks,
                                     config.stack_map_entries);
        }
        if (config.count_map_entries > 0) {
            bpf_map__set_max_entries(skel_->maps.stack_counts,
                                     config.count_map_entries);
        }
        if (on_cpu_profile_bpf__load(skel_) != 0) {
            on_cpu_profile_bpf__destroy(skel_);
            skel_ = nullptr;
            return Status::Error(StatusCode::kInternal,
                                 "on_cpu_profile: skeleton load failed "
                                 "(BPF verifier?)");
        }

        // 过滤条件在 attach 之前写入，避免启动瞬间采到无关进程。
        WriteFilterMap(bpf_map__fd(skel_->maps.target_pids),
                       config.target_pids);
        WriteNameMap(bpf_map__fd(skel_->maps.target_names),
                     config.target_names);
        uint32_t flags = 0;
        if (config.user_stacks)
            flags |= kCfgUserStacks;
        if (config.kernel_stacks)
            flags |= kCfgKernelStacks;
        uint32_t key = 0;
        bpf_map_update_elem(bpf_map__fd(skel_->maps.cfg_flags), &key, &flags,
                            BPF_ANY);
        uint32_t gate = 0;
        bpf_map_update_elem(bpf_map__fd(skel_->maps.collection_gate), &key,
                            &gate, BPF_ANY);

        std::vector<uint32_t> pids = config.target_pids;
        for (uint32_t pid : ResolveNames(config.target_names)) {
            pids.push_back(pid);
        }
        if (pids.empty()) {
            on_cpu_profile_bpf__destroy(skel_);
            skel_ = nullptr;
            return Status::Error(StatusCode::kNotFound,
                                 "on_cpu_profile: no matching target process");
        }
        const int prog_fd = bpf_program__fd(skel_->progs.on_cpu);

        struct perf_event_attr attr = {};
        attr.size = sizeof(attr);
        attr.type = PERF_TYPE_SOFTWARE;
        attr.config = PERF_COUNT_SW_CPU_CLOCK;
        attr.sample_freq = config.sample_hz;
        attr.freq = 1;
        attr.disabled = 1;
        attr.inherit = 1;
        attr.wakeup_events = 1;

        for (uint32_t pid : pids) {
            const int fd =
                static_cast<int>(PerfEventOpen(&attr, static_cast<pid_t>(pid)));
            if (fd < 0) {
                IL_WARN("on_cpu_profile: perf_event_open(pid={}) failed: {}",
                        pid, std::strerror(errno));
                continue;
            }
            if (ioctl(fd, PERF_EVENT_IOC_SET_BPF, prog_fd) != 0) {
                IL_WARN(
                    "on_cpu_profile: PERF_EVENT_IOC_SET_BPF(pid={}) "
                    "failed: {}",
                    pid, std::strerror(errno));
                close(fd);
                continue;
            }
            perf_fds_.push_back(fd);
        }
        if (perf_fds_.empty()) {
            on_cpu_profile_bpf__destroy(skel_);
            skel_ = nullptr;
            return Status::Error(StatusCode::kPermissionDenied,
                                 "on_cpu_profile: no perf event could be "
                                 "attached (check permissions)");
        }
        IL_INFO("on_cpu_profile: attached {} perf events at {} Hz",
                perf_fds_.size(), config.sample_hz);
        return Status::Ok();
    }

    Status Pause() override {
        if (!skel_)
            return Status::Ok();
        SetGate(0);
        for (int fd : perf_fds_)
            ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
        return Status::Ok();
    }

    Status Resume() override {
        if (!skel_) {
            return Status::Error(StatusCode::kUnavailable,
                                 "on_cpu_profile: not started");
        }
        for (int fd : perf_fds_)
            ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
        SetGate(1);
        return Status::Ok();
    }

    Status Stop() override {
        if (perf_fds_.empty() && !skel_)
            return Status::Ok();
        if (skel_)
            SetGate(0);
        for (int fd : perf_fds_) {
            ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
            close(fd);
        }
        perf_fds_.clear();
        if (skel_) {
            on_cpu_profile_bpf__destroy(skel_);
            skel_ = nullptr;
        }
        return Status::Ok();
    }

    Status Snapshot(std::vector<OnCpuStackCount>* out) override {
        if (!out) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "on_cpu_profile: null snapshot output");
        }
        out->clear();
        if (!skel_)
            return Status::Ok();

        const int counts_fd = bpf_map__fd(skel_->maps.stack_counts);
        const int stacks_fd = bpf_map__fd(skel_->maps.stacks);
        il_stack_key key = {};
        il_stack_key next = {};
        bool first = true;
        while (true) {
            const int err =
                bpf_map_get_next_key(counts_fd, first ? nullptr : &key, &next);
            if (err != 0)
                break;
            first = false;
            key = next;

            uint64_t count = 0;
            if (bpf_map_lookup_elem(counts_fd, &key, &count) != 0)
                continue;
            if (count == 0)
                continue;

            OnCpuStackCount record;
            record.pid = key.pid;
            record.tid = key.tid;
            record.comm.assign(key.comm, strnlen(key.comm, TASK_COMM_LEN));
            record.kernel_stack_id = key.kernel_stack_id;
            record.user_stack_id = key.user_stack_id;
            record.count = count;
            for (const auto& frame :
                 LookupBpfStackTrace(stacks_fd, key.kernel_stack_id)) {
                record.kernel_addresses.push_back(frame.address);
            }
            for (const auto& frame :
                 LookupBpfStackTrace(stacks_fd, key.user_stack_id)) {
                record.user_addresses.push_back(frame.address);
            }
            out->push_back(std::move(record));
        }
        return Status::Ok();
    }

   private:
    void SetGate(uint32_t value) {
        if (!skel_)
            return;
        uint32_t key = 0;
        bpf_map_update_elem(bpf_map__fd(skel_->maps.collection_gate), &key,
                            &value, BPF_ANY);
    }

    struct on_cpu_profile_bpf* skel_ = nullptr;
    std::vector<int> perf_fds_;
};

}  // namespace

std::shared_ptr<OnCpuProfileBackend> CreateDefaultOnCpuProfileBackend() {
    return std::make_shared<EbpfOnCpuProfileBackend>();
}

}  // namespace illuminator

#else  // !ILLUMINATOR_HAVE_EBPF

// 理论上的编译保护：这个文件只在 ebpf 配置下被选中。
#error "on_cpu_profile_backend_ebpf.cc requires ILLUMINATOR_HAVE_EBPF"

#endif
