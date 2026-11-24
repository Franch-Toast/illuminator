// Pipeline 的控制模板：仅在这里把业务虚钩子连接到私有执行器。
// 内部回调借用 this，不持有 Pipeline 强引用，避免自引用；MakePipeline 的
// deleter 在进入子类析构前排空执行器，保证借用指针与子类资源同时有效。
#include "core/engine/pipeline.h"
#include "core/engine/detail/pipeline_executor.h"
namespace illuminator {
namespace {
Status Uninitialized() {
    return Status::Error(StatusCode::kConflict, "initialize pipeline first");
}
template <typename Fn>
Status Guard(Fn&& fn) {
    try {
        return fn();
    } catch (const std::exception& e) {
        return Status::Error(StatusCode::kInternal, e.what());
    } catch (...) {
        return Status::Error(StatusCode::kInternal, "pipeline hook threw");
    }
}
}  // namespace
Pipeline::Pipeline() = default;
Pipeline::~Pipeline() {
    // 基类析构时子类成员已被销毁，此时再 Stop/调用虚钩子为时已晚。
    if (HasActiveResources())
        std::terminate();
}
Status Pipeline::Init(const std::string& id, const ConfigValue& config,
                      const EngineConfig& engine, uint32_t revision) {
    if (executor_)
        return Status::Error(StatusCode::kConflict,
                             "pipeline already initialized");
    if (id.empty() || !revision)
        return Status::Error(StatusCode::kInvalidArgument,
                             "pipeline requires id and positive revision");
    auto st = ValidateEngineConfig(engine);
    if (!st.ok())
        return st;
    return Guard([&] {
        auto status = OnInit(config);
        if (!status.ok())
            return status;
        const auto d = Describe();
        auto callbacks = std::make_shared<detail::ExecutorCallbacks>();
        callbacks->name = d.name;
        callbacks->output_types = d.output_types;
        callbacks->run = [this](const auto& e, auto& p, auto& o) {
            return OnEvent(e, p, o);
        };
        callbacks->check_support = [this] { return OnCheckSupport(); };
        callbacks->start = [this] { return OnStartResources(); };
        callbacks->pause = [this] { return OnPauseProduction(); };
        callbacks->resume = [this] { return OnResumeProduction(); };
        callbacks->stop = [this] { return OnStopResources(); };
        callbacks->reconfigure = [this](const ConfigValue& c) {
            return OnReconfigure(c);
        };
        callbacks->triggers = [this] { return OnTriggers(); };
        auto executor = std::make_unique<detail::PipelineExecutor>(
            id, detail::ResolveChannelCapacity(engine.channel.size),
            detail::ResolveDropPolicy(engine.channel.drop_policy),
            engine.channel.backpressure_high, engine.channel.backpressure_low);
        status = executor->BindCallbacks(id, std::move(callbacks), revision);
        if (!status.ok())
            return status;
        id_ = id;
        executor_ = std::move(executor);
        return Status::Ok();
    });
}
Status Pipeline::AddOutput(const std::string& id,
                           std::shared_ptr<Output> output) {
    return executor_ ? executor_->AddSink(id, std::move(output))
                     : Uninitialized();
}
void Pipeline::SetProcessPool(std::shared_ptr<ThreadPool> p) {
    if (executor_)
        executor_->SetProcessPool(std::move(p));
}
void Pipeline::SetSinkPool(std::shared_ptr<ThreadPool> p) {
    if (executor_)
        executor_->SetSinkPool(std::move(p));
}
void Pipeline::SetEventLoop(EventLoop* loop) {
    if (executor_)
        executor_->SetEventLoop(loop);
}
Status Pipeline::Start() {
    return executor_ ? executor_->Start() : Uninitialized();
}
Status Pipeline::Pause() {
    return executor_ ? executor_->Pause() : Uninitialized();
}
Status Pipeline::Resume() {
    return executor_ ? executor_->Resume() : Uninitialized();
}
Status Pipeline::Reconfigure(const ConfigValue& c) {
    return executor_ ? executor_->Reconfigure(id_, c) : Uninitialized();
}
Status Pipeline::Stop(std::chrono::milliseconds timeout) {
    return executor_ ? executor_->Stop(timeout) : Status::Ok();
}
bool Pipeline::IsRunning() const {
    return executor_ && executor_->IsRunning();
}
bool Pipeline::HasActiveResources() const {
    return executor_ && executor_->HasActiveResources();
}
Status Pipeline::Trigger(PipelineEvent event) {
    return executor_ ? executor_->Trigger("", std::move(event))
                     : Uninitialized();
}
Status Pipeline::Enqueue(DataBatchPtr batch) {
    return Trigger(PipelineEvent::Data(std::move(batch)));
}
Status Pipeline::InjectFlush() {
    return Trigger(PipelineEvent::Signal(PipelineEventKind::kFlush));
}
bool Pipeline::WaitIdle(std::chrono::milliseconds timeout) {
    return !executor_ || executor_->WaitIdle(timeout);
}
ExecutionSnapshot Pipeline::GetSnapshot() const {
    return executor_ ? executor_->GetSnapshot() : ExecutionSnapshot{};
}
std::unordered_map<std::string, std::string> Pipeline::ResourceInfo() const {
    return OnResourceInfo();
}
}  // namespace illuminator
