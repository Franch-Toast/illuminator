// SystemNetworkSource 单元测试：首轮基线、速率、loopback/接口过滤。

#include "collectors/system_network/system_network_source.h"

#include <chrono>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "core/testing/fake_proc_fs.h"
#include "core/testing/fixtures.h"
#include "core/testing/manual_clock.h"

namespace illuminator {
namespace {

const char* kNetDevReset =
    "Inter-|   Receive                                                |  "
    "Transmit\n"
    " face |bytes    packets errs drop fifo frame compressed multicast|bytes   "
    " packets errs drop fifo colls carrier compressed\n"
    "  eth0: 4000000 40000 2 9 0 0 0 0 2000000 30000 1 3 0 0 0 0\n";

const char* kNetDevLater =
    "Inter-|   Receive                                                |  "
    "Transmit\n"
    " face |bytes    packets errs drop fifo frame compressed multicast|bytes   "
    " packets errs drop fifo colls carrier compressed\n"
    "    lo: 1010000 10100 0 0 0 0 0 0 1010000 10100 0 0 0 0 0 0\n"
    "  eth0: 5010000 50100 2 11 0 0 0 0 3010000 40100 1 4 0 0 0 0\n"
    " wlan0: 2000000 20000 5 20 0 0 0 0 1000000 15000 4 8 0 0 0 0\n";

const FieldValue* FindField(const Record& record, const char* key) {
    for (const auto& [name, value] : record.fields) {
        if (name == key)
            return &value;
    }
    return nullptr;
}

double FieldDouble(const Record& record, const char* key) {
    const FieldValue* value = FindField(record, key);
    if (value == nullptr)
        return -1.0;
    if (const auto* d = std::get_if<double>(value))
        return *d;
    if (const auto* u = std::get_if<uint64_t>(value)) {
        return static_cast<double>(*u);
    }
    return -1.0;
}

std::string InterfaceLabel(const Record& record) {
    for (const auto& label : record.labels) {
        if (label.key == "interface")
            return std::string(label.value);
    }
    return {};
}

const Record* FindInterface(const DataBatch& batch, const std::string& name) {
    for (const auto& record : batch.records()) {
        if (InterfaceLabel(record) == name)
            return &record;
    }
    return nullptr;
}

class SystemNetworkSourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        fs_ = std::make_shared<testing::FakeProcFs>();
        fs_->SetFile("/proc/net/dev", testing::fixtures::kProcNetDev);
        source_ = std::make_shared<SystemNetworkSource>(
            fs_, [this] { return clock_.Now(); });
    }

    std::shared_ptr<testing::FakeProcFs> fs_;
    testing::ManualClock clock_;
    std::shared_ptr<SystemNetworkSource> source_;
};

TEST_F(SystemNetworkSourceTest, FirstCollectOnlyBuildsBaseline) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value()->Empty());
}

TEST_F(SystemNetworkSourceTest, ComputesRatesAndExcludesLoopback) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/net/dev", kNetDevLater);
    clock_.Advance(std::chrono::seconds(2));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const DataBatch& batch = *result.value();
    ASSERT_EQ(batch.records().size(), 2u);  // lo 默认排除
    EXPECT_EQ(FindInterface(batch, "lo"), nullptr);

    const Record* eth0 = FindInterface(batch, "eth0");
    ASSERT_NE(eth0, nullptr);
    // Δrx_bytes=10000, Δtx_bytes=10000, Δpackets=100，窗口 2s。
    EXPECT_DOUBLE_EQ(FieldDouble(*eth0, "rx_bytes_per_sec"), 5000.0);
    EXPECT_DOUBLE_EQ(FieldDouble(*eth0, "tx_bytes_per_sec"), 5000.0);
    EXPECT_DOUBLE_EQ(FieldDouble(*eth0, "rx_packets_per_sec"), 50.0);
    EXPECT_DOUBLE_EQ(FieldDouble(*eth0, "rx_dropped"), 11.0);
}

TEST_F(SystemNetworkSourceTest, InterfaceFilterKeepsOnlyListed) {
    ConfigValue config;
    config.Set("interfaces._size", "1");
    config.Set("interfaces.0", "eth0");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/net/dev", kNetDevLater);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(InterfaceLabel(result.value()->records().front()), "eth0");
}

TEST_F(SystemNetworkSourceTest, LoopbackCanBeIncludedExplicitly) {
    ConfigValue config;
    config.Set("interfaces._size", "1");
    config.Set("interfaces.0", "lo");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/net/dev", kNetDevLater);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(InterfaceLabel(result.value()->records().front()), "lo");
}

TEST_F(SystemNetworkSourceTest, CounterRegressionSkipsRates) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/net/dev", kNetDevReset);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const Record* eth0 = FindInterface(*result.value(), "eth0");
    ASSERT_NE(eth0, nullptr);
    EXPECT_EQ(FindField(*eth0, "rx_bytes_per_sec"), nullptr);
}

}  // namespace
}  // namespace illuminator
