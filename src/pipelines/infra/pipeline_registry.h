// 按完整业务/输出能力注册工厂。注册表只保护工厂表，不持锁调用用户工厂，
// 允许工厂复用其他构造工具。每次 Create 必须返回独立的可变实例。
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/engine/pipeline.h"
#include "core/engine/output.h"
namespace illuminator {
template <typename T>
class FactoryRegistry {
   public:
    using Factory = std::function<std::shared_ptr<T>()>;
    static FactoryRegistry& Instance() {
        static FactoryRegistry r;
        return r;
    }
    void Register(const std::string& name, Factory factory) {
        std::lock_guard<std::mutex> lock(mutex_);
        factories_[name] = std::move(factory);
    }
    std::shared_ptr<T> Create(const std::string& name) const {
        Factory f;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = factories_.find(name);
            if (it == factories_.end())
                return nullptr;
            f = it->second;
        }
        return f();
    }
    std::vector<std::string> List() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> names;
        for (const auto& e : factories_)
            names.push_back(e.first);
        return names;
    }

   private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Factory> factories_;
};
using PipelineRegistry = FactoryRegistry<Pipeline>;
using OutputRegistry = FactoryRegistry<Output>;
}  // namespace illuminator
