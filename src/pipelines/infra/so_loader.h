// ============================================================================
// Illuminator SoLoader — 动态库（.so）Pipeline 加载器
// ============================================================================
//
// SoLoader 负责在运行时通过 dlopen/dlsym 加载共享库（.so）格式的 Pipeline。
// 这使得用户可以开发和部署独立的 Pipeline 动态库，无需重新编译主程序。
//
// 加载流程：
// ==========
// 1. dlopen(path, RTLD_NOW | RTLD_LOCAL)
//    - RTLD_NOW: 立即解析所有符号（而非懒加载），可以在加载时发现缺失符号
//    - RTLD_LOCAL: Pipeline 符号不对外暴露，避免符号冲突
//
// 2. dlsym(handle, "illuminator_pipeline_describe")
//    - 查找约定的导出函数 illuminator_pipeline_describe
//    - 该函数返回 IlPipelineDescriptor* 描述 Pipeline 信息
//
// 3. 保存 handle（用于后续 dlclose）和 descriptor
//
// 生命周期管理：
// ==============
// SoLoader、已注册工厂与实例共享库 token；最后一个 token 释放时 dlclose。
// 实例的具体析构必须完成后才释放 token，不能仅随加载器析构就提前卸载。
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
#include "pipelines/api/pipeline_api.h"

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

    Status LoadPipeline(const std::string& path) {
        if (!IsPathAllowed(path)) {
            return Status::Error(
                StatusCode::kPermissionDenied,
                "Pipeline path '" + path +
                    "' is not under any allowed pipeline directory");
        }

        void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            return Status::Error(StatusCode::kInternal,
                                 std::string("dlopen failed: ") + dlerror());
        }

        // 第二步：查找导出符号 illuminator_pipeline_describe
        auto describe_fn = reinterpret_cast<IlPipelineDescribeFn>(
            dlsym(handle, IL_PIPELINE_EXPORT_NAME));
        if (!describe_fn) {
            dlclose(handle);  // 找不到符号，立即释放
            return Status::Error(
                StatusCode::kInvalidArgument,
                std::string("API 1/2/3 extensions are unsupported; "
                            "API 4 requires symbol: ") +
                    IL_PIPELINE_EXPORT_NAME);
        }

        // 第三步：调用 describe 函数获取 Pipeline 描述符
        const IlPipelineDescriptor* desc = describe_fn();
        if (!desc) {
            dlclose(handle);
            return Status::Error(StatusCode::kInternal,
                                 "Pipeline describe() returned null");
        }

        // 第四步：校验 API 版本兼容性
        if (desc->api_version != IL_PIPELINE_API_VERSION) {
            const std::string message =
                std::string("Pipeline '") +
                (desc->name ? desc->name : "<unnamed>") + "' API version " +
                std::to_string(desc->api_version) + " != host version " +
                std::to_string(IL_PIPELINE_API_VERSION);
            dlclose(handle);
            return Status::Error(StatusCode::kInvalidArgument, message);
        }

        if (!desc->name || !desc->version || !desc->create || !desc->destroy) {
            dlclose(handle);
            return Status::Error(StatusCode::kInvalidArgument,
                                 "incomplete pipeline descriptor");
        }
        handles_.emplace_back(handle, [](void* library) { dlclose(library); });
        descriptors_.push_back(desc);  // 保存描述符
        return Status::Ok();
    }

    std::shared_ptr<void> Library(size_t index) const {
        return handles_.at(index);
    }

    // ---- 获取所有已加载 Pipeline 的描述符 ----
    const std::vector<const IlPipelineDescriptor*>& Descriptors() const {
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
    std::vector<const IlPipelineDescriptor*> descriptors_;
    std::vector<std::string> allowed_dirs_;
};

}  // namespace illuminator
