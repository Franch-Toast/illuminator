// PluginManager 单元测试：配置构建、启动/停止、暂停/恢复、版本冲突与
// 动态 Sink 删除。使用本地轻量插件，避免依赖真实 /proc 和文件系统。

#include "plugin/infra/plugin_manager.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#include "core/common/data_batch.h"
#include "plugin/api/sink_plugin.h"
#include "plugin/api/source_plugin.h"

namespace illuminator {
namespace {

class PmTestSource : public SourcePlugin {
public:
    const char* Name() const override { return "pm_test_source"; }
    const char* Version() const override { return "1.0.0"; }
    uint32_t IntervalMs() const override { return interval_ms_; }

    Status Init(const ConfigValue& config) override {
        interval_ms_ = static_cast<uint32_t>(config["interval_ms"].AsInt(20));
        return Status::Ok();
    }
    Status Reconfigure(const ConfigValue& config) override {
        const int64_t value = config["interval_ms"].AsInt(interval_ms_);
        if (value <= 0) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "interval_ms must be positive");
        }
        interval_ms_ = static_cast<uint32_t>(value);
        return Status::Ok();
    }
    Status Pause() override {
        paused_.store(true);
        return Status::Ok();
    }
    Status Resume() override {
        paused_.store(false);
        return Status::Ok();
    }
    Status PauseCollection() override { return Pause(); }
    Status ResumeCollection() override { return Resume(); }

    StatusOr<DataBatchPtr> Collect() override {
        if (paused_.load()) {
            return std::make_shared<DataBatch>(DataBatch::Type::kMetrics);
        }
        ++collections_;
        auto batch = std::make_shared<DataBatch>(DataBatch::Type::kMetrics);
        auto& record = batch->AddRecord();
        record.SetField(batch->InternString("value"), uint64_t{1});
        return batch;
    }

    uint64_t collections() const { return collections_.load(); }

private:
    std::atomic<uint32_t> interval_ms_{20};
    std::atomic<bool> paused_{false};
    std::atomic<uint64_t> collections_{0};
};

class PmTestSink : public SinkPlugin {
public:
    const char* Name() const override { return "pm_test_sink"; }
    const char* Version() const override { return "1.0.0"; }
    Status Write(ConstDataBatchPtr batch) override {
        if (!batch) return Status::Ok();
        writes_.fetch_add(batch->Size());
        return Status::Ok();
    }
    Status Flush() override { return Status::Ok(); }
    uint64_t writes() const { return writes_.load(); }

private:
    std::atomic<uint64_t> writes_{0};
};

RuntimeConfig MakeConfig(const std::string& run_mode = "shared") {
    RuntimeConfig config;
    config.api_version = 1;
    config.engine.collect_pool_threads = 1;
    config.engine.process_pool_threads = 1;
    config.engine.sink_pool_threads = 1;

    PluginInstanceSpec source;
    source.id = "src";
    source.type = "pm_test_source";
    source.run_mode = run_mode;
    source.config.Set("interval_ms", 20);
    config.plugins.push_back(source);

    PluginInstanceSpec sink;
    sink.id = "sink";
    sink.type = "pm_test_sink";
    sink.run_mode = run_mode;
    config.plugins.push_back(sink);

    PipelineSpec pipeline;
    pipeline.name = "test_pipeline";
    pipeline.source = "src";
    pipeline.sinks = {"sink"};
    config.pipelines.push_back(pipeline);
    return config;
}

class PluginManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto& registry = PluginRegistry::Instance();
        registry.RegisterSource("pm_test_source", [] {
            return std::make_unique<PmTestSource>();
        });
        registry.RegisterSink("pm_test_sink", [] {
            return std::make_unique<PmTestSink>();
        });
        // PluginManager 是进程级单例；每个用例从“已停止 + 未配置”开始，
        // 避免前一用例的 applied_ 状态影响断言。
        auto& manager = PluginManager::Instance();
        manager.Stop();
        ASSERT_TRUE(manager.ApplyConfig(RuntimeConfig{}).ok());
        ASSERT_FALSE(manager.HasAppliedConfig());
    }

    void TearDown() override { PluginManager::Instance().Stop(); }
};

TEST_F(PluginManagerTest, BuildsAndRunsConfiguredPipeline) {
    auto& manager = PluginManager::Instance();
    ASSERT_TRUE(manager.ApplyConfig(MakeConfig()).ok());
    ASSERT_TRUE(manager.HasAppliedConfig());
    ASSERT_TRUE(manager.Start().ok());
    EXPECT_TRUE(manager.IsRunning());

    // 让定时器触发几轮；管理面没有公开 pipeline 计数，此处验证状态一致。
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto snapshot = manager.GetSnapshot("src");
    ASSERT_TRUE(snapshot.ok());
    EXPECT_EQ(snapshot.value().role, "source");
    EXPECT_EQ(snapshot.value().applied_state, "running");
    EXPECT_EQ(snapshot.value().pipeline, "test_pipeline");

    ASSERT_TRUE(manager.Stop().ok());
    EXPECT_FALSE(manager.IsRunning());
    auto stopped = manager.GetSnapshot("src");
    ASSERT_TRUE(stopped.ok());
    EXPECT_EQ(stopped.value().applied_state, "stopped");
}

TEST_F(PluginManagerTest, PauseAndResumeUpdateState) {
    auto& manager = PluginManager::Instance();
    ASSERT_TRUE(manager.ApplyConfig(MakeConfig()).ok());
    ASSERT_TRUE(manager.Start().ok());

    auto paused = manager.Pause("src");
    ASSERT_TRUE(paused.ok()) << paused.status().message();
    auto snapshot = manager.GetSnapshot("src");
    ASSERT_TRUE(snapshot.ok());
    EXPECT_EQ(snapshot.value().applied_state, "paused");

    auto resumed = manager.Resume("src");
    ASSERT_TRUE(resumed.ok()) << resumed.status().message();
    snapshot = manager.GetSnapshot("src");
    ASSERT_TRUE(snapshot.ok());
    EXPECT_EQ(snapshot.value().applied_state, "running");
}

TEST_F(PluginManagerTest, ReconfigureChecksRevision) {
    auto& manager = PluginManager::Instance();
    ASSERT_TRUE(manager.ApplyConfig(MakeConfig()).ok());
    ASSERT_TRUE(manager.Start().ok());

    auto initial = manager.GetSnapshot("src");
    ASSERT_TRUE(initial.ok());
    ASSERT_EQ(initial.value().applied_revision, 1u);

    ConfigValue updated;
    updated.Set("interval_ms", 50);
    auto stale = manager.Reconfigure("src", updated, 99);
    EXPECT_FALSE(stale.ok());
    EXPECT_EQ(stale.status().code(), StatusCode::kConflict);

    auto applied = manager.Reconfigure("src", updated, 1);
    ASSERT_TRUE(applied.ok()) << applied.status().message();
    auto snapshot = manager.GetSnapshot("src");
    ASSERT_TRUE(snapshot.ok());
    EXPECT_EQ(snapshot.value().applied_revision, 2u);

    auto operation = manager.GetOperation(applied.value());
    ASSERT_TRUE(operation.ok());
    EXPECT_TRUE(operation.value().status.ok());
    EXPECT_EQ(operation.value().kind, "reconfigure");
}

TEST_F(PluginManagerTest, RejectsProcessAndDedicatedRunModes) {
    auto& manager = PluginManager::Instance();
    EXPECT_EQ(manager.ApplyConfig(MakeConfig("process")).code(),
              StatusCode::kUnimplemented);
    EXPECT_EQ(manager.ApplyConfig(MakeConfig("dedicated")).code(),
              StatusCode::kUnimplemented);
}

TEST_F(PluginManagerTest, RemovesSinkWhileRunning) {
    auto& manager = PluginManager::Instance();
    ASSERT_TRUE(manager.ApplyConfig(MakeConfig()).ok());
    ASSERT_TRUE(manager.Start().ok());

    auto removed = manager.RemoveInstance("sink");
    ASSERT_TRUE(removed.ok()) << removed.status().message();
    EXPECT_FALSE(manager.GetSnapshot("sink").ok());
    EXPECT_TRUE(manager.GetSnapshot("src").ok());

    // 非 Sink 在运行中不可删除。
    auto source_remove = manager.RemoveInstance("src");
    EXPECT_FALSE(source_remove.ok());
    EXPECT_EQ(source_remove.status().code(), StatusCode::kConflict);
}

TEST_F(PluginManagerTest, ApplyConfigRejectsWhileRunning) {
    auto& manager = PluginManager::Instance();
    ASSERT_TRUE(manager.ApplyConfig(MakeConfig()).ok());
    ASSERT_TRUE(manager.Start().ok());
    EXPECT_EQ(manager.ApplyConfig(MakeConfig()).code(),
              StatusCode::kConflict);
}

TEST_F(PluginManagerTest, UnknownTypeFailsApply) {
    auto& manager = PluginManager::Instance();
    RuntimeConfig config = MakeConfig();
    config.plugins[0].type = "not_registered";
    auto status = manager.ApplyConfig(config);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), StatusCode::kNotFound);
    EXPECT_FALSE(manager.HasAppliedConfig());
}

TEST_F(PluginManagerTest, MissingSinkReferenceIsRejected) {
    auto& manager = PluginManager::Instance();
    RuntimeConfig config = MakeConfig();
    config.pipelines[0].sinks = {"missing"};
    auto status = manager.ApplyConfig(config);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), StatusCode::kNotFound);
}

}  // namespace
}  // namespace illuminator
