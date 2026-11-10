// ============================================================================
// Illuminator SoLoader — 动态库（.so）模块加载器
// ============================================================================
//
// SoLoader 负责在运行时通过 dlopen/dlsym 加载共享库（.so）格式的模块。
// 这使得用户可以开发和部署独立的模块动态库，无需重新编译主程序。
//
// 加载流程：
// ==========
// 1. dlopen(path, RTLD_NOW | RTLD_LOCAL)
//    - RTLD_NOW: 立即解析所有符号（而非懒加载），可以在加载时发现缺失符号
//    - RTLD_LOCAL: 模块符号不对外暴露，避免符号冲突
//
// 2. dlsym(handle, "illuminator_module_describe")
//    - 查找约定的导出函数 illuminator_module_describe
//    - 该函数返回 IlModuleDescriptor* 描述模块信息
//
// 3. 保存 handle（用于后续 dlclose）和 descriptor
//
// 生命周期管理：
// ==============
// SoLoader 析构时自动 dlclose 所有加载的库，防止内存泄漏。
// ============================================================================

#pragma once

#include <dlfcn.h>
#include <climits>
#include <cstdlib>
#include <string>
#include <memory>
#include <vector>

#include "core/common/logging.h"
#include "core/common/status.h"
#include "modules/api/module_api.h"

namespace illuminator {

class SoLoader {
   public:
    ~SoLoader() = default;

    void SetAllowedDirs(std::vector<std::string> dirs) {
        allowed_dirs_ = std::move(dirs);
    }

    const std::vector<std::string>& AllowedDirs() const {
        return allowed_dirs_;
    }

    Status LoadModule(const std::string& path) {
        if (!IsPathAllowed(path)) {
            return Status::Error(
                StatusCode::kPermissionDenied,
                "Module path '" + path +
                    "' is not under any allowed module directory");
        }

        void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            return Status::Error(StatusCode::kInternal,
                                 std::string("dlopen failed: ") + dlerror());
        }

        // 第二步：查找导出符号 illuminator_module_describe
        auto describe_fn = reinterpret_cast<IlModuleDescribeFn>(
            dlsym(handle, IL_MODULE_EXPORT_NAME));
        if (!describe_fn) {
            dlclose(handle);  // 找不到符号，立即释放
            return Status::Error(StatusCode::kInvalidArgument,
                                 std::string("API 1/2 plugins are unsupported; "
                                             "API 3 requires symbol: ") +
                                     IL_MODULE_EXPORT_NAME);
        }

        // 第三步：调用 describe 函数获取模块描述符
        const IlModuleDescriptor* desc = describe_fn();
        if (!desc) {
            dlclose(handle);
            return Status::Error(StatusCode::kInternal,
                                 "Module describe() returned null");
        }

        // 第四步：校验 API 版本兼容性
        if (desc->api_version != IL_MODULE_API_VERSION) {
            const std::string message =
                std::string("Module '") +
                (desc->name ? desc->name : "<unnamed>") + "' API version " +
                std::to_string(desc->api_version) + " != host version " +
                std::to_string(IL_MODULE_API_VERSION);
            dlclose(handle);
            return Status::Error(StatusCode::kInvalidArgument, message);
        }

        if (!desc->name || !desc->version || !desc->create || !desc->destroy) {
            dlclose(handle);
            return Status::Error(StatusCode::kInvalidArgument,
                                 "incomplete module descriptor");
        }
        handles_.emplace_back(handle, [](void* library) { dlclose(library); });
        descriptors_.push_back(desc);  // 保存描述符
        return Status::Ok();
    }

    std::shared_ptr<void> Library(size_t index) const {
        return handles_.at(index);
    }

    // ---- 获取所有已加载模块的描述符 ----
    const std::vector<const IlModuleDescriptor*>& Descriptors() const {
        return descriptors_;
    }

   private:
    bool IsPathAllowed(const std::string& path) const {
        if (allowed_dirs_.empty())
            return true;

        char resolved[PATH_MAX];
        if (!realpath(path.c_str(), resolved))
            return false;
        std::string abs_path(resolved);

        for (auto& dir : allowed_dirs_) {
            char dir_resolved[PATH_MAX];
            if (!realpath(dir.c_str(), dir_resolved))
                continue;
            std::string abs_dir(dir_resolved);
            if (abs_dir.back() != '/')
                abs_dir += '/';
            if (abs_path.compare(0, abs_dir.size(), abs_dir) == 0) {
                return true;
            }
        }
        return false;
    }

    std::vector<std::shared_ptr<void>> handles_;
    std::vector<const IlModuleDescriptor*> descriptors_;
    std::vector<std::string> allowed_dirs_;
};

}  // namespace illuminator
