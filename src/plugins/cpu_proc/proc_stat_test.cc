#include "src/plugins/cpu_proc/proc_stat.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

#include <gtest/gtest.h>

namespace {

std::string Fixture(const std::string& file) {
    const char* dir = std::getenv("TEST_SRCDIR");
    const char* workspace = std::getenv("TEST_WORKSPACE");
    std::string root = dir ? std::string(dir) + "/" + workspace + "/" : "";
    std::ifstream in(root + "src/plugins/cpu_proc/testdata/" + file);
    EXPECT_TRUE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

TEST(ProcStat, ParsesBothFramesAndGuestDoesNotCountTwice) {
    auto first = std::make_unique<proc_snapshot>();
    auto second = std::make_unique<proc_snapshot>();
    const auto a = Fixture("frame1/stat");
    const auto b = Fixture("frame2/stat");
    ASSERT_TRUE(proc_parse_stat(a.data(), a.size(), first.get()));
    ASSERT_TRUE(proc_parse_stat(b.data(), b.size(), second.get()));
    EXPECT_EQ(first->cpus[0].count, 10);
    EXPECT_EQ(first->cpus[2].ticks[0], 40);
    EXPECT_EQ(second->ctxt, 2200);
    EXPECT_EQ(second->intr, 1060);
    EXPECT_EQ(second->forks, 110);
    EXPECT_EQ(second->running, 3);
    EXPECT_EQ(second->blocked, 0);
    EXPECT_EQ(second->fields, 31u);
    double usage = -1;
    ASSERT_TRUE(proc_cpu_usage(&first->cpus[0], &second->cpus[0], &usage));
    EXPECT_DOUBLE_EQ(usage, 30.0);  // delta total=100, idle+iowait=70.
    ASSERT_TRUE(proc_cpu_usage(&first->cpus[1], &second->cpus[1], &usage));
    EXPECT_DOUBLE_EQ(usage, 30.0);
    double rate = 0;
    ASSERT_TRUE(proc_counter_rate(first->ctxt, second->ctxt, 1000000000,
                                  3000000000, &rate));
    EXPECT_DOUBLE_EQ(rate, 100.0);
    ASSERT_TRUE(proc_counter_rate(first->intr, second->intr, 1000000000,
                                  3000000000, &rate));
    EXPECT_DOUBLE_EQ(rate, 30.0);
}

TEST(ProcStat, FourFieldKernelAndMissingOptionalFields) {
    auto sample = std::make_unique<proc_snapshot>();
    const std::string stat = "cpu 1 2 3 4\ncpu7 1 2 3 4";
    ASSERT_TRUE(proc_parse_stat(stat.data(), stat.size(), sample.get()));
    EXPECT_EQ(sample->fields, 0u);
    EXPECT_EQ(sample->cpus[0].count, 4);
    EXPECT_EQ(sample->cpus[8].count, 4);
    EXPECT_EQ(sample->cpus[1].count, 0);
    EXPECT_EQ(sample->cpus[0].ticks[4], 0u);
}

TEST(ProcStat, RejectsCorruptOrOutOfRangeCounters) {
    auto sample = std::make_unique<proc_snapshot>();
    for (const std::string bad :
         {"cpu 1 2 3", "ctxt 20\n", "cpu 1 -2 3 4",
          "cpu 18446744073709551616 2 3 4", "cpu 1x 2 3 4",
          "cpu 1 2 3 4\ncpu 2 3 4 5", "cpu1024 1 2 3 4"}) {
        EXPECT_FALSE(proc_parse_stat(bad.data(), bad.size(), sample.get()))
            << bad;
    }
}

TEST(ProcStat, WarmupZeroTimeAndCounterResetsNeverProduceNonfiniteValues) {
    proc_cpu first{}, second{};
    double value = 0;
    EXPECT_FALSE(proc_cpu_usage(&first, &second, &value));
    first.count = second.count = 4;
    first.ticks[0] = second.ticks[0] = 1;
    EXPECT_FALSE(proc_cpu_usage(&first, &second, &value));
    second.ticks[0] = 0;
    EXPECT_FALSE(proc_cpu_usage(&first, &second, &value));
    EXPECT_FALSE(proc_counter_rate(1, 2, 3, 3, &value));
    EXPECT_FALSE(proc_counter_rate(2, 1, 3, 4, &value));
    EXPECT_FALSE(proc_counter_rate(1, 2, 4, 3, &value));
}

TEST(ProcStat, LoadavgFixturesAndMalformedInput) {
    const auto text = Fixture("frame2/loadavg");
    double loads[3]{};
    ASSERT_TRUE(proc_parse_loadavg(text.data(), text.size(), loads));
    EXPECT_DOUBLE_EQ(loads[0], 1.5);
    EXPECT_DOUBLE_EQ(loads[1], 0.75);
    EXPECT_DOUBLE_EQ(loads[2], 0.2);
    for (const std::string bad :
         {"", "1 2", "nan 2 3", "-1 2 3", "1. 2 3", "1x 2 3"})
        EXPECT_FALSE(proc_parse_loadavg(bad.data(), bad.size(), loads)) << bad;
}

}  // namespace
