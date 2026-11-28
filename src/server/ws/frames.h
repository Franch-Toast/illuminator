#pragma once
#include "src/data/batch_builder.h"
#include <array>
#include <set>
#include <map>
namespace illuminator::server::ws {
enum Type : uint8_t {
    Hello = 1,
    Dict = 2,
    Data = 3,
    Event = 4,
    Ping = 5,
    Pong = 6,
    Subscribe = 7,
    Resync = 8
};
using Bytes = std::vector<uint8_t>;
struct Payload {
    std::shared_ptr<const void> owner;
    const uint8_t* data = nullptr;
    size_t size = 0;
};
struct Frame {
    uint8_t type;
    uint32_t flags = 0;
    Payload payload;
};
struct Subscription {
    std::set<uint32_t> instances;
    std::set<std::string> metrics;
    uint32_t cadence_ms = 1000, max_points = 2000;
    uint64_t since_ns = 0;
};
void u16(Bytes&, uint16_t);
void u32(Bytes&, uint32_t);
void u64(Bytes&, uint64_t);
void str(Bytes&, const std::string&);
uint16_t get16(const uint8_t*);
uint32_t get32(const uint8_t*);
uint64_t get64(const uint8_t*);
Payload payload(Bytes);
Payload payload(std::shared_ptr<const data::BatchPool::Batch>);
std::array<uint8_t, 16> header(const Frame&, uint32_t seq);
Frame hello(uint64_t session, uint64_t epoch_ns);
Frame dictionary(const data::SeriesRegistry::Dictionary&, bool more);
Frame heartbeat(uint8_t type, uint64_t epoch_ns);
Frame event(uint8_t severity, uint32_t instance, uint64_t epoch_ns,
            const std::string& code, const std::string& message);
Frame resync(uint32_t reason, uint64_t last_good, uint32_t dropped);
bool parse_subscription(const uint8_t* bytes, size_t length, Subscription* out);
// Rebuilds only when instance/metric/time filtering actually removes samples.
Payload filter(const Payload&, const data::SeriesRegistry::Dictionary&,
               const Subscription&, std::map<uint32_t, uint64_t>* watermarks);
// Preserve every sample while respecting the per-frame point limit.
std::vector<Payload> split(const Payload&, uint32_t max_points);
}  // namespace illuminator::server::ws
