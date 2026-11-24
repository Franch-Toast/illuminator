// 执行器与业务协议的回归验证：保护事件顺序、配置和资源边界。
#include <gtest/gtest.h>
#include "core/common/yaml_config_loader.h"

namespace illuminator {
TEST(YamlConfigTest, LoadsCoreSettingsWithoutApplicationLayer) {
    auto result = YamlConfigLoader::LoadFromString(R"(
global:
  log_level: debug
  data_dir: /tmp/core-data
  pipeline_dirs: [/tmp/plugins]
engine:
  process_pool_threads: 3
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
    ASSERT_EQ(result.value().pipeline_dirs.size(), 1u);
    EXPECT_EQ(result.value().pipeline_dirs[0], "/tmp/plugins");
    EXPECT_EQ(result.value().engine.process_pool_threads, 3u);
    EXPECT_EQ(result.value().engine.sink_pool_threads, 2u);
    EXPECT_EQ(result.value().engine.channel.size, "small");
    EXPECT_EQ(result.value().engine.channel.drop_policy, "drop_oldest");
    EXPECT_DOUBLE_EQ(result.value().engine.channel.backpressure_high, 0.7);
    EXPECT_DOUBLE_EQ(result.value().engine.channel.backpressure_low, 0.1);
}

TEST(YamlConfigTest, RejectsInvalidCoreConfiguration) {
    for (const char* invalid :
         {"global: {log_level: invalid}", "engine: {channel: {size: enormous}}",
          "engine: {channel: {drop_policy: ignore}}",
          "engine: {channel: {backpressure_high: 0.1, backpressure_low: 0.9}}",
          "engine: {channel: {backpressure_high: 1.1}}", "global: [broken"}) {
        EXPECT_FALSE(YamlConfigLoader::LoadFromString(invalid).ok()) << invalid;
    }
}
TEST(YamlConfigTest, ParsesPipelineWithNestedConfigAndOwnedOutputs) {
    auto c = YamlConfigLoader::LoadFromString(R"(
api_version: 4
pipelines:
  - id: cpu
    type: system_cpu
    config_revision: 7
    config:
      interval_ms: 500
      exclude: [sda1, sdb1]
    outputs:
      - id: file
        type: recording
        config: {auto_start: true}
)");
    ASSERT_TRUE(c.ok()) << c.status().message();
    ASSERT_EQ(c->pipelines.size(), 1u);
    EXPECT_EQ(c->api_version, 4u);
    EXPECT_EQ(c->pipelines[0].config["interval_ms"].AsInt(), 500);
    EXPECT_EQ(c->pipelines[0].config["exclude"].AsList().size(), 2u);
    EXPECT_EQ(c->pipelines[0].outputs[0].type, "recording");
    EXPECT_EQ(c->ToRuntimeConfig().pipelines[0].config_revision, 7u);
}
TEST(YamlConfigTest, RejectsOldTopologyAndMalformedPipelines) {
    for (const auto* invalid :
         {"api_version: 2", "api_version: 3", "plugins: []", "modules: []",
          "global: {plugin_dirs: []}", "engine: {collect_pool_threads: 1}",
          "pipelines: [{id: a, type: t}]",
          "pipelines: [{id: a, type: t, steps: []}]",
          "pipelines: [{id: a, type: t, outputs: [{id: f, type: s}, {id: f, "
          "type: s}]}]",
          "pipelines: [{id: a, type: t, config_revision: 0, outputs: [{id: f, "
          "type: s}]}]",
          "engine: {event_loop_threads: 2}",
          "engine: {channel: {backpressure_high: .nan}}"})
        EXPECT_FALSE(YamlConfigLoader::LoadFromString(invalid).ok()) << invalid;
}
}  // namespace illuminator
