// ============================================================================
// StackSymbolizerProcessor — 把堆栈地址解析为函数名/模块
// ============================================================================
//
// 输入：DataBatch::kProfile，StackSample 的 kernel_stack/user_stack 中只有
//       StackFrame::address（eBPF 采样只记录 IP，用户态不做符号化）。
// 输出：原地填充 function_name / module_name，地址始终保留，便于缺失调试
//       信息时仍能查看原始 IP。
//
// 用户栈：
//   /proc/<pid>/maps 找到地址所属的 ELF 映射，换算成文件内偏移
//   (addr - map.start + map.offset)，再用 ElfSymbolCache 二分查找；
//   找不到 .symtab 时回退到 /usr/lib/debug 或 build-id 调试文件。
//
// 内核栈：
//   读取 /proc/kallsyms（需要相应权限；无权限时地址保留，函数名为空）。
//
// 配置：
//   resolve_user     默认 true
//   resolve_kernel   默认 true
//   demangle         默认 true（仅用户态 C++ 符号）
//
// 缓存：
//   - maps 按 PID 缓存，TTL 5 秒（进程 dlopen 后能及时刷新）；
//   - ELF 符号表按路径永久缓存（受进程生命周期限制）；
//   - 符号化失败也缓存，避免每批重复读同一文件。
// ============================================================================

#pragma once

#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/common/data_batch.h"
#include "core/common/logging.h"
#include "core/common/status.h"
#include "core/common/config.h"
#include "processing/common/stack_symbol_resolver.h"

namespace illuminator {

class StackSymbolizerProcessor {
   public:
    using MapProvider = std::function<std::vector<ProcMapEntry>(uint32_t pid)>;
    using UserSymbolResolver =
        std::function<std::string(const std::string& path, uint64_t offset)>;
    using KernelSymbolResolverFn = std::function<std::string(uint64_t addr)>;

    const char* Name() const { return "stack_symbolizer"; }
    const char* Version() const { return "1.0.0"; }

    Status Init(const ConfigValue& config) { return ApplyConfig(config); }
    Status Reconfigure(const ConfigValue& config) {
        return ApplyConfig(config);
    }

    StatusOr<DataBatchPtr> Process(DataBatchPtr input) {
        if (!input)
            return input;
        for (auto& sample : input->stack_samples()) {
            if (resolve_user_) {
                ResolveFrames(*input, sample.pid, sample.user_stack,
                              /*kernel=*/false);
            }
            if (resolve_kernel_) {
                ResolveFrames(*input, sample.pid, sample.kernel_stack,
                              /*kernel=*/true);
            }
        }
        return input;
    }

    // 测试接缝：替换 maps/符号查询，避免依赖真实进程与 ELF 文件。
    void SetResolversForTest(MapProvider maps, UserSymbolResolver user,
                             KernelSymbolResolverFn kernel) {
        maps_for_test_ = std::move(maps);
        user_for_test_ = std::move(user);
        kernel_for_test_ = std::move(kernel);
    }

   private:
    struct MapsCacheEntry {
        std::vector<ProcMapEntry> maps;
        std::chrono::steady_clock::time_point loaded_at;
    };

    struct ElfCacheEntry {
        ElfSymbolCache cache;
        bool loaded = false;
    };

    Status ApplyConfig(const ConfigValue& config) {
        for (const auto& entry : config.Raw()) {
            const std::string base =
                entry.first.substr(0, entry.first.find('.'));
            if (base != "resolve_user" && base != "resolve_kernel" &&
                base != "demangle" && !entry.first.empty()) {
                return Status::Error(StatusCode::kInvalidArgument,
                                     "stack_symbolizer: unknown config key '" +
                                         entry.first + "'");
            }
        }
        resolve_user_ = config["resolve_user"].AsBool(true);
        resolve_kernel_ = config["resolve_kernel"].AsBool(true);
        demangle_ = config["demangle"].AsBool(true);
        return Status::Ok();
    }

    void ResolveFrames(DataBatch& batch, uint32_t pid,
                       std::vector<StackFrame>& frames, bool kernel) {
        for (auto& frame : frames) {
            if (!frame.function_name.empty() || frame.address == 0)
                continue;

            std::string name;
            std::string module;
            if (kernel) {
                name = ResolveKernel(frame.address);
                module = "kernel";
            } else {
                const ProcMapEntry* map = FindMap(pid, frame.address);
                if (map == nullptr || map->path.empty())
                    continue;
                const uint64_t offset =
                    map->offset + (frame.address - map->start);
                name = ResolveUser(map->path, offset);
                module = BaseName(map->path);
            }
            if (name.empty())
                continue;
            if (!kernel && demangle_)
                name = DemangleSymbol(name, true);
            frame.function_name = batch.InternString(name);
            frame.module_name = batch.InternString(module);
        }
    }

    const ProcMapEntry* FindMap(uint32_t pid, uint64_t address) {
        if (maps_for_test_) {
            cache_scratch_ = maps_for_test_(pid);
            return LookupIn(cache_scratch_, address);
        }

        const auto now = std::chrono::steady_clock::now();
        auto it = maps_cache_.find(pid);
        if (it == maps_cache_.end() ||
            now - it->second.loaded_at > std::chrono::seconds(5)) {
            MapsCacheEntry entry;
            entry.maps = ReadMaps(pid);
            entry.loaded_at = now;
            it = maps_cache_.insert_or_assign(pid, std::move(entry)).first;
        }
        return LookupIn(it->second.maps, address);
    }

    static const ProcMapEntry* LookupIn(const std::vector<ProcMapEntry>& maps,
                                        uint64_t address) {
        // maps 按地址升序；线性扫描足够（单进程通常几十到几百条），
        // 且避免了每次排序/二分所需的额外状态。
        for (const auto& entry : maps) {
            if (address >= entry.start && address < entry.end)
                return &entry;
        }
        return nullptr;
    }

    static std::vector<ProcMapEntry> ReadMaps(uint32_t pid) {
        std::vector<ProcMapEntry> entries;
        std::ifstream file("/proc/" + std::to_string(pid) + "/maps");
        if (!file.is_open())
            return entries;
        std::string line;
        while (std::getline(file, line)) {
            ProcMapEntry entry;
            if (ParseProcMapsLine(line, &entry)) {
                entries.push_back(std::move(entry));
            }
        }
        return entries;
    }

    std::string ResolveUser(const std::string& path, uint64_t offset) {
        if (user_for_test_)
            return user_for_test_(path, offset);

        auto it = elf_cache_.find(path);
        if (it == elf_cache_.end()) {
            ElfCacheEntry entry;
            entry.loaded =
                entry.cache.Load(path) || TryLoadDebugInfo(path, entry.cache);
            it = elf_cache_.emplace(path, std::move(entry)).first;
        }
        if (!it->second.loaded)
            return {};
        return it->second.cache.Resolve(offset);
    }

    std::string ResolveKernel(uint64_t address) {
        if (kernel_for_test_)
            return kernel_for_test_(address);
        if (!kernel_loaded_) {
            kernel_loaded_ = true;
            kernel_ready_ = kernel_.Load().ok();
            if (!kernel_ready_) {
                IL_WARN(
                    "stack_symbolizer: /proc/kallsyms unavailable; "
                    "kernel frames keep raw addresses");
            }
        }
        return kernel_ready_ ? kernel_.Resolve(address) : std::string();
    }

    static std::string BaseName(const std::string& path) {
        const auto slash = path.rfind('/');
        return slash == std::string::npos ? path : path.substr(slash + 1);
    }

    bool resolve_user_ = true;
    bool resolve_kernel_ = true;
    bool demangle_ = true;

    std::unordered_map<uint32_t, MapsCacheEntry> maps_cache_;
    std::vector<ProcMapEntry> cache_scratch_;
    std::unordered_map<std::string, ElfCacheEntry> elf_cache_;
    KernelSymbolResolver kernel_;
    bool kernel_loaded_ = false;
    bool kernel_ready_ = false;

    MapProvider maps_for_test_;
    UserSymbolResolver user_for_test_;
    KernelSymbolResolverFn kernel_for_test_;
};

}  // namespace illuminator
