// ============================================================================
// 完整业务 Pipeline 的公共基类。
// 子类拥有采集器、缓存和处理工具，通过受保护钩子直接表达业务流程；基类的
// final 控制方法统一保证事件顺序、预算续跑、输出排空和资源启停，禁止绕过。
// 每个 Pipeline 仅持有一个内部执行器，不创建专属线程。
// ============================================================================
#pragma once
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include "core/common/config.h"
#include "core/engine/event_loop.h"
#include "core/engine/output.h"
#include "core/engine/pipeline_event.h"
#include "core/threading/thread_pool.h"

namespace illuminator {
namespace detail {
class PipelineExecutor;
}
struct PipelineDescription {
    std::string name, version = "1.0.0", description;
    std::vector<DataBatch::Type> output_types;
};
class Pipeline {
   public:
    // 析构不调用子类钩子；销毁前必须完成 Stop。推荐统一使用 MakePipeline。
    virtual ~Pipeline();
    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;
    // 类型描述只读且稳定；与实例 id 无关，输出类型用于启动前兼容检查。
    virtual PipelineDescription Describe() const = 0;
    // 每个对象仅初始化一次。Init 解析业务配置并构造内部执行器，不开启生产资源。
    virtual Status Init(const std::string& id, const ConfigValue& config,
                        const EngineConfig& engine = {},
                        uint32_t revision = 1) final;
    const std::string& id() const { return id_; }
    // Init 后、Start 前挂接本实例独占的输出，多个输出可在 SinkPool 并发。
    virtual Status AddOutput(const std::string& id,
                             std::shared_ptr<Output> output) final;
    // 设施由宿主持有；Init 后、Start 前配置。EventLoop 必须晚于 Pipeline 停止。
    virtual void SetProcessPool(std::shared_ptr<ThreadPool> pool) final;
    virtual void SetSinkPool(std::shared_ptr<ThreadPool> pool) final;
    virtual void SetEventLoop(EventLoop* loop) final;
    // 生命周期调用来自管理线程；业务钩子内不能同步等待自身 Pause/Stop。
    virtual Status Start() final;
    virtual Status Pause() final;
    virtual Status Resume() final;
    virtual Status Reconfigure(const ConfigValue& config) final;
    // timeout 约束排空等待，不抢占同步资源调用；失败后必须保留对象重试。
    virtual Status Stop(
        std::chrono::milliseconds timeout = std::chrono::seconds(5)) final;
    bool IsRunning() const;
    bool HasActiveResources() const;
    // 多生产者安全入队；成功只表示准入，不代表业务完成或写盘成功。
    Status Trigger(PipelineEvent event);
    Status Enqueue(DataBatchPtr batch);
    Status InjectFlush();
    // 等待当前已接纳工作排空；持续定时输入时不表示业务已停止。
    bool WaitIdle(std::chrono::milliseconds timeout = std::chrono::seconds(5));
    ExecutionSnapshot GetSnapshot() const;
    // 管理器只在静默点调用，随后缓存结果；查询请求不直接执行资源方法。
    std::unordered_map<std::string, std::string> ResourceInfo() const;

   protected:
    Pipeline();
    // 初始化只解析配置，不开始生产；失败状态应能用普通成员析构回收。
    virtual Status OnInit(const ConfigValue&) { return Status::Ok(); }
    virtual Status OnCheckSupport() const { return Status::Ok(); }
    // Start 即使部分失败也可能进入 Stop，资源清理须支持部分初始化与重试。
    virtual Status OnStartResources() { return Status::Ok(); }
    // 暂停生产但保留最终读取能力；EndInput 在此之后、OnStopResources 之前。
    virtual Status OnPauseProduction() { return Status::Ok(); }
    virtual Status OnResumeProduction() { return Status::Ok(); }
    virtual Status OnStopResources() { return Status::Ok(); }
    // 静默点调用，先验证后提交；失败不能污染当前配置和聚合基线。
    virtual Status OnReconfigure(const ConfigValue&) {
        return Status::Error(StatusCode::kRequiresRestart,
                             "pipeline configuration requires rebuild");
    }
    // 同一事件的全部续跑完成前，不会调用下一事件；子类直接调用普通组件。
    virtual Status OnEvent(const PipelineEvent&, PipelineProgress&,
                           PipelineOutput&) = 0;
    // 资源启动后获取 fd；关闭 fd 必须晚于执行器撤销监听与排空。
    virtual std::vector<PipelineTrigger> OnTriggers() const { return {}; }
    virtual std::unordered_map<std::string, std::string> OnResourceInfo()
        const {
        return {};
    }

   private:
    std::string id_;
    std::unique_ptr<detail::PipelineExecutor> executor_;
};

// 所有权入口先 Stop 再执行具体析构，保证在途虚调用结束时子类成员仍存活。
// 超时等待使用无限期限；资源永久清理失败时终止，绝不继续销毁仍在使用的对象。
// 正常管理路径会保留失败实例并允许显式重试，不会触发这里的最终兜底。
template <typename T, typename... Args>
std::shared_ptr<T> MakePipeline(Args&&... args) {
    static_assert(std::is_base_of<Pipeline, T>::value,
                  "T must derive from Pipeline");
    return std::shared_ptr<T>(new T(std::forward<Args>(args)...), [](T* p) {
        if (!p->Stop(std::chrono::milliseconds::max()).ok())
            std::terminate();
        delete p;
    });
}
}  // namespace illuminator
