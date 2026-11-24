// 命令行宿主：解析运行参数、构造 Pipeline 配置并展示快照；业务编排位于
// pipelines。
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <set>
#include <thread>

#include "core/common/config.h"
#include "core/common/logging.h"
#include "core/common/version_generated.h"
#include "core/common/yaml_config_loader.h"
#include "core/engine/infrastructure_manager.h"
#include "core/engine/pipeline.h"
#include "pipelines/infra/builtin_pipelines.h"
#include "pipelines/infra/pipeline_manager.h"
#include "outputs/recording_sink/recording_sink.h"
#include "storage/sqlite_backend/sqlite_backend.h"

namespace {
using namespace illuminator;
volatile std::sig_atomic_t interrupted = 0;
void SignalHandler(int) {
    interrupted = 1;
}

// 无特权的合成业务 Pipeline：用于验证调度、异步录制和退出流程。
class DemoPipeline final : public Pipeline {
   public:
    PipelineDescription Describe() const override {
        return {
            "demo_counter", "1", "合成计数采集", {DataBatch::Type::kMetrics}};
    }

   protected:
    std::vector<PipelineTrigger> OnTriggers() const override {
        return {
            {PipelineEventKind::kTimer, std::chrono::milliseconds(50), -1, 0}};
    }
    Status OnEvent(const PipelineEvent& e, PipelineProgress&,
                   PipelineOutput& out) override {
        if (e.kind != PipelineEventKind::kTimer)
            return Status::Ok();
        auto b = std::make_shared<DataBatch>(DataBatch::Type::kMetrics);
        auto& r = b->AddRecord();
        r.timestamp = NowTimestamp();
        r.SetField(b->InternString("value"), ++counter_);
        return out.Emit(std::move(b));
    }

   private:
    int64_t counter_ = 0;  // 仅由本 Pipeline 的串行主流程访问。
};

struct Options {
    std::string command;
    std::string config;
    std::string source;
    std::string sink = "recording";
    std::string output_dir;
    std::string pid;
    std::string output;
    int sample_hz = 49;
    int duration = 1;
};

void Usage() {
    std::cout
        << "Illuminator core runtime\n"
        << "Usage: illuminator <demo|run|profile|pipelines|storage|version> "
           "[options]\n"
        << "  demo                 Run a synthetic Source -> RecordingSink "
           "pipeline\n"
        << "  run --source <name>  Run a registered pipeline (including .so "
           "pipelines)\n"
        << "  run --config <path>  Run business pipelines declared in YAML\n"
        << "  profile --pid <list> Collect on-CPU folded stacks for processes\n"
        << "  --sink <name>        Registered output (default: recording)\n"
        << "  --config <path>      Core YAML configuration\n"
        << "  --duration <sec>     Run for 1..86400 seconds (default: 1)\n"
        << "  --output-dir <path>  Recording directory (default: "
           "global.data_dir)\n"
        << "  --output <path>      profile: folded stack output (default "
           "/tmp/on_cpu.folded)\n"
        << "  --sample-hz <n>      profile: samples per second (1..999, "
           "default 49)\n";
}

// 配置驱动运行：实例创建、Pipeline 装配与生命周期全部交给 PipelineManager。
int RunManaged(const Options& options, const GlobalConfig& config) {
    auto& manager = PipelineManager::Instance();
    Status status = manager.ApplyConfig(config.ToRuntimeConfig());
    if (!status.ok()) {
        IL_ERROR("ApplyConfig: {}", status.ToString());
        return 1;
    }
    status = manager.Start();
    if (!status.ok()) {
        IL_ERROR("Start: {}", status.ToString());
        manager.Stop();
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(options.duration);
    while (!interrupted && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    status = manager.Stop();

    for (const auto& spec : config.pipelines) {
        auto snapshot = manager.GetSnapshot(spec.id);
        if (!snapshot.ok())
            continue;
        std::cout << "pipeline=" << spec.id << " type=" << spec.type
                  << " state=" << snapshot->applied_state
                  << " revision=" << snapshot->applied_revision
                  << " session=" << snapshot->runtime.session_id
                  << " completion=" << snapshot->runtime.completion << '\n';
        std::cout << "batches=" << snapshot->runtime.batches
                  << " records=" << snapshot->runtime.records
                  << " errors=" << snapshot->runtime.errors << '\n';
        for (const auto& output : spec.outputs) {
            const auto prefix = output.id + ".";
            const auto& info = snapshot->resource_info;
            if (info.count(prefix + "recording"))
                std::cout << "recorded_batches="
                          << info.at(prefix + "recorded_batches")
                          << " recording=" << info.at(prefix + "recording")
                          << '\n';
        }
        if (snapshot->runtime.errors)
            status = Status::Error(StatusCode::kInternal, snapshot->last_error);
    }
    return status.ok() ? 0 : 1;
}

int Run(const Options& options, const GlobalConfig& config) {
    if (options.command == "demo")
        PipelineRegistry::Instance().Register(
            "demo_counter", [] { return MakePipeline<DemoPipeline>(); });
    GlobalConfig runtime = config;
    runtime.api_version = 4;
    runtime.pipelines.clear();
    PipelineSpec pipeline;
    pipeline.id = "input";
    pipeline.type = options.command == "demo" ? "demo_counter" : options.source;
    OutputSpec output;
    output.id = "output";
    output.type = options.sink;
    output.config.Set("feature_name", pipeline.type);
    output.config.Set("output_dir", options.output_dir.empty()
                                        ? config.data_dir
                                        : options.output_dir);
    output.config.Set("auto_start", "true");
    pipeline.outputs = {output};
    runtime.pipelines = {pipeline};
    return RunManaged(options, runtime);
}

}  // namespace

int main(int argc, char** argv) {
    using namespace illuminator;
    if (argc < 2) {
        Usage();
        return 2;
    }
    Options options;
    options.command = argv[1];
    if (options.command == "--help" || options.command == "help") {
        Usage();
        return 0;
    }
    if (options.command != "demo" && options.command != "run" &&
        options.command != "profile" && options.command != "pipelines" &&
        options.command != "storage" && options.command != "version") {
        Usage();
        return 2;
    }
    for (int i = 2; i < argc; ++i) {
        std::string option = argv[i];
        if (option == "--help") {
            Usage();
            return 0;
        }
        if (i + 1 == argc) {
            std::cerr << "Missing value: " << option << '\n';
            return 2;
        }
        std::string value = argv[++i];
        if (option == "--config")
            options.config = value;
        else if (option == "--source")
            options.source = value;
        else if (option == "--sink")
            options.sink = value;
        else if (option == "--output-dir")
            options.output_dir = value;
        else if (option == "--pid")
            options.pid = value;
        else if (option == "--output")
            options.output = value;
        else if (option == "--sample-hz") {
            auto result = std::from_chars(
                value.data(), value.data() + value.size(), options.sample_hz);
            if (result.ec != std::errc{} ||
                result.ptr != value.data() + value.size() ||
                options.sample_hz < 1 || options.sample_hz > 999) {
                std::cerr << "Invalid sample-hz: " << value << '\n';
                return 2;
            }
        } else if (option == "--duration") {
            auto result = std::from_chars(
                value.data(), value.data() + value.size(), options.duration);
            if (result.ec != std::errc{} ||
                result.ptr != value.data() + value.size() ||
                options.duration < 1 || options.duration > 86400) {
                std::cerr << "Invalid duration: " << value << '\n';
                return 2;
            }
        } else {
            std::cerr << "Unknown option: " << option << '\n';
            return 2;
        }
    }
    if (options.command == "version") {
        std::cout << kBuildVersion << '\n';
        return 0;
    }
    // run 既可以走 --source 单 Pipeline 路径，也可以走 --config 中的
    // pipelines/outputs； 具体校验在读取配置后完成。
    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);
    try {
        GlobalConfig config;
        if (!options.config.empty()) {
            auto loaded = YamlConfigLoader::LoadFromFile(options.config);
            if (!loaded.ok()) {
                std::cerr << loaded.status().message() << '\n';
                return 1;
            }
            config = std::move(*loaded);
        }
        GetDefaultLogger();
        spdlog::set_level(spdlog::level::from_str(config.log_level));
        ConfigureFileLogging(config.log_file, config.log_max_size,
                             config.log_max_files);
        RegisterBuiltinPipelines();
        auto& manager = PipelineManager::Instance();
        auto status = manager.LoadPipelinesFromDirs(config.pipeline_dirs);
        if (!status.ok()) {
            IL_ERROR("Pipeline loading: {}", status.message());
            return 1;
        }
        if (options.command == "pipelines") {
            manager.PrintRegisteredPipelines();
            return 0;
        }
        if (options.command == "storage") {
            for (const auto& name : StorageFactory::Instance().Available())
                std::cout << name << '\n';
            return 0;
        }
        if (options.command == "profile") {
            if (options.pid.empty()) {
                std::cerr << "profile requires --pid <pid[,pid...]>\n";
                return 2;
            }
            // 程序化选择 On-CPU 完整 Pipeline 及 folded_stack 输出，
            // 便于没有 YAML 时直接验证 eBPF 采样链路。
            GlobalConfig profile = config;
            profile.api_version = 4;
            profile.pipelines.clear();

            PipelineSpec source;
            source.id = "profile";
            source.type = "on_cpu_profile";
            source.config.Set("sample_hz", int64_t{options.sample_hz});
            source.config.Set("interval_ms", 1000);
            size_t pid_count = 0;
            size_t start = 0;
            while (start <= options.pid.size()) {
                size_t comma = options.pid.find(',', start);
                if (comma == std::string::npos)
                    comma = options.pid.size();
                const std::string token =
                    options.pid.substr(start, comma - start);
                if (!token.empty()) {
                    source.config.Set(
                        "target_pids." + std::to_string(pid_count), token);
                    ++pid_count;
                }
                if (comma == options.pid.size())
                    break;
                start = comma + 1;
            }
            if (pid_count == 0) {
                std::cerr << "profile requires a non-empty --pid\n";
                return 2;
            }
            source.config.Set("target_pids._size", pid_count);
            OutputSpec sink;
            sink.id = "folded";
            sink.type = "folded_stack";
            sink.config.Set("output", options.output.empty()
                                          ? "/tmp/on_cpu.folded"
                                          : options.output);
            source.outputs = {sink};
            profile.pipelines.push_back(source);
            return RunManaged(options, profile);
        }
        if (options.command == "run" && !config.pipelines.empty()) {
            return RunManaged(options, config);
        }
        if (options.command == "run" && options.source.empty()) {
            std::cerr
                << "run requires --source <name> or a config with pipelines\n";
            return 2;
        }
        return Run(options, config);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
