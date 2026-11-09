#include <gtest/gtest.h>
#include "core/common/yaml_config_loader.h"

namespace illuminator {
TEST(YamlConfigTest, LoadsCoreSettingsWithoutApplicationLayer) {
    auto result = YamlConfigLoader::LoadFromString(R"(
global:
  log_level: debug
  data_dir: /tmp/core-data
  plugin_dirs: [/tmp/plugins]
engine:
  collect_pool_threads: 3
  sink_pool_threads: 2
  channel:
    size: small
    drop_policy: drop_oldest
    backpressure_high: 0.7
    backpressure_low: 0.1
)");
    ASSERT_TRUE(result.ok()) << result.status().message();
    EXPECT_EQ(result.value().log_level, "debug");
    EXPECT_EQ(result.value().data_dir, "/tmp/core-data");
    ASSERT_EQ(result.value().plugin_dirs.size(), 1u);
    EXPECT_EQ(result.value().plugin_dirs[0], "/tmp/plugins");
    EXPECT_EQ(result.value().engine.collect_pool_threads, 3u);
    EXPECT_EQ(result.value().engine.sink_pool_threads, 2u);
    EXPECT_EQ(result.value().engine.channel.size, "small");
    EXPECT_EQ(result.value().engine.channel.drop_policy, "drop_oldest");
    EXPECT_DOUBLE_EQ(result.value().engine.channel.backpressure_high, 0.7);
    EXPECT_DOUBLE_EQ(result.value().engine.channel.backpressure_low, 0.1);
}

TEST(YamlConfigTest, RejectsInvalidCoreConfiguration) {
    for (const char* invalid : {
            "global: {log_level: invalid}",
            "engine: {channel: {size: enormous}}",
            "engine: {channel: {drop_policy: ignore}}",
            "engine: {channel: {backpressure_high: 0.1, backpressure_low: 0.9}}",
            "engine: {channel: {backpressure_high: 1.1}}",
            "global: [broken"}) {
        EXPECT_FALSE(YamlConfigLoader::LoadFromString(invalid).ok()) << invalid;
    }
}
TEST(YamlConfigTest, ParsesPluginsPipelinesAndNestedConfig) {
    auto result = YamlConfigLoader::LoadFromString(R"(
api_version: 1
engine:
  process_pool_threads: 4
plugins:
  - id: cpu
    type: system_cpu
    config:
      interval_ms: 500
      per_cpu: false
      exclude: [sda1, sdb1]
  - id: out
    type: recording
    run_mode: shared
pipelines:
  - name: cpu_pipe
    source: cpu
    processors: []
    sinks: [out]
)");
    ASSERT_TRUE(result.ok()) << result.status().message();
    const GlobalConfig& config = result.value();
    ASSERT_EQ(config.api_version, 1u);
    EXPECT_EQ(config.engine.process_pool_threads, 4u);
    ASSERT_EQ(config.plugins.size(), 2u);
    EXPECT_EQ(config.plugins[0].id, "cpu");
    EXPECT_EQ(config.plugins[0].type, "system_cpu");
    EXPECT_EQ(config.plugins[0].config["interval_ms"].AsInt(), 500);
    EXPECT_FALSE(config.plugins[0].config["per_cpu"].AsBool(true));
    auto exclude = config.plugins[0].config["exclude"].AsList();
    ASSERT_EQ(exclude.size(), 2u);
    EXPECT_EQ(exclude[0], "sda1");
    EXPECT_EQ(config.plugins[1].run_mode, "shared");

    ASSERT_EQ(config.pipelines.size(), 1u);
    EXPECT_EQ(config.pipelines[0].name, "cpu_pipe");
    EXPECT_EQ(config.pipelines[0].source, "cpu");
    ASSERT_EQ(config.pipelines[0].sinks.size(), 1u);
    EXPECT_EQ(config.pipelines[0].sinks[0], "out");

    auto runtime = config.ToRuntimeConfig();
    EXPECT_EQ(runtime.plugins.size(), 2u);
    EXPECT_EQ(runtime.pipelines.size(), 1u);
}

TEST(YamlConfigTest, RejectsInvalidRuntimeConfiguration) {
    for (const char* invalid : {
            // 未知顶层键
            "unknown: 1",
            // 未知插件字段
            "plugins: [{id: a, type: t, bogus: 1}]",
            // 缺少 type
            "plugins: [{id: a}]",
            // 重复 id
            "plugins: [{id: a, type: t}, {id: a, type: u}]",
            // pipeline 引用不存在的实例
            "plugins: [{id: a, type: t}]\n"
            "pipelines: [{name: p, source: missing, sinks: [a]}]",
            // 同一实例在多个位置复用
            "plugins: [{id: a, type: t}]\n"
            "pipelines: [{name: p, source: a, sinks: [a]}]",
            // 未知 pipeline 字段
            "plugins: [{id: a, type: t}]\n"
            "pipelines: [{name: p, source: a, sinks: [a], extra: 1}]",
            // 未知 run_mode
            "plugins: [{id: a, type: t, run_mode: process}]",
            // api_version 不支持
            "api_version: 2"}) {
        EXPECT_FALSE(YamlConfigLoader::LoadFromString(invalid).ok())
            << invalid;
    }
}

}  // namespace illuminator
