#include "src/server/server.h"
#include "src/server/ws/session.h"
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <gtest/gtest.h>
#include <fstream>
namespace illuminator::server {
namespace {
using namespace ws;
TEST(Wire, V2GoldenAndDictionaryOwner) {
    auto h = hello(0x1122334455667788ULL, 0x8877665544332211ULL);
    const auto first = header(h, 1);
    Bytes frame(first.begin(), first.end());
    frame.insert(frame.end(), h.payload.data, h.payload.data + h.payload.size);
    std::ifstream fixture("web/src/tests/fixtures/ws-v2-hello.hex");
    std::string hex;
    ASSERT_TRUE(fixture >> hex);
    ASSERT_EQ(hex.size(), frame.size() * 2);
    for (size_t i = 0; i < frame.size(); ++i)
        EXPECT_EQ(frame[i], std::stoul(hex.substr(2 * i, 2), nullptr, 16)) << i;

    auto e = std::make_shared<data::SeriesEntry>();
    e->id = 11;
    e->instance = 42;
    e->value_type = IL_TYPE_GAUGE;
    e->metric = "cpu";
    e->unit = "%";
    e->labels = {{"cpu", "total"}};
    auto d = dictionary({e}, true);
    EXPECT_EQ(get32(d.payload.data), 1u);
    EXPECT_EQ(get32(d.payload.data + 4), 11u);
    EXPECT_EQ(get32(d.payload.data + 8), 42u);
    EXPECT_EQ(d.payload.data[12], IL_TYPE_GAUGE);
    EXPECT_EQ(d.flags, 2u);
    auto terminal = dictionary({}, false);
    EXPECT_EQ(terminal.payload.size, 4u);
    EXPECT_EQ(get32(terminal.payload.data), 0u);
    EXPECT_EQ(terminal.flags, 0u);
}
TEST(Wire, QueueBoundsRetainControlAndHeartbeat) {
    Outbox queue(80, 2);
    EXPECT_EQ(queue.push(heartbeat(Ping, 1)), 0);
    EXPECT_EQ(queue.push({Data, 0, payload(Bytes(20))}), 0);
    EXPECT_EQ(queue.push({Data, 0, payload(Bytes(20))}), 1);
    EXPECT_EQ(queue.pop().type, Ping);
    EXPECT_EQ(queue.discard_data(), 1u);
    EXPECT_TRUE(queue.empty());
    Outbox controls(24, 1);
    EXPECT_EQ(controls.push(heartbeat(Ping, 1)), 0);
    EXPECT_EQ(controls.push(heartbeat(Pong, 2)), -1);
    EXPECT_FALSE(heartbeat_expired(14999999999ULL, 0));
    EXPECT_TRUE(heartbeat_expired(15000000000ULL, 0));
}
class TestView : public control::View {
   public:
    Json snapshot() const override { return {{"health", {{"status", "ok"}}}}; }
    Json metrics(const control::MetricQuery&) const override {
        return Json::object();
    }
};
Bytes read(boost::beast::websocket::stream<boost::beast::tcp_stream>& socket) {
    boost::beast::flat_buffer buffer;
    socket.read(buffer);
    auto text = boost::beast::buffers_to_string(buffer.data());
    return Bytes(text.begin(), text.end());
}
void send(boost::beast::websocket::stream<boost::beast::tcp_stream>& socket,
          Frame f, uint32_t seq) {
    auto h = header(f, seq);
    Bytes b(h.begin(), h.end());
    b.insert(b.end(), f.payload.data, f.payload.data + f.payload.size);
    socket.write(boost::asio::buffer(b));
}
TEST(Wire, NetworkHelloResyncDictTerminalAndStrictSequence) {
    TestView view;
    Commands commands;
    Hub hub;
    Server server(view, commands, &hub);
    ASSERT_TRUE(server.start({"127.0.0.1:0", "", 2}).empty());
    boost::asio::io_context io;
    boost::beast::websocket::stream<boost::beast::tcp_stream> socket(io);
    socket.next_layer().expires_after(std::chrono::seconds(3));
    socket.next_layer().connect(
        {boost::asio::ip::make_address("127.0.0.1"), server.port()});
    socket.handshake("localhost", "/api/v1/stream");
    socket.binary(true);
    auto hello_bytes = read(socket), empty_dict = read(socket);
    EXPECT_EQ(hello_bytes[2], 2);
    EXPECT_EQ(hello_bytes[3], Hello);
    EXPECT_EQ(get32(hello_bytes.data() + 4), 1u);
    EXPECT_EQ(get16(hello_bytes.data() + 16), 2);
    EXPECT_EQ(empty_dict[3], Dict);
    EXPECT_EQ(get32(empty_dict.data() + 4), 2u);
    EXPECT_EQ(get32(empty_dict.data() + 16), 0u);
    uint32_t previous = get32(empty_dict.data() + 4);
    send(socket, resync(3, 0, 0), 1);
    auto reset = read(socket), terminal = read(socket);
    EXPECT_EQ(reset[3], Resync);
    EXPECT_EQ(terminal[3], Dict);
    EXPECT_EQ(get32(terminal.data() + 16), 0u);
    EXPECT_GT(get32(reset.data() + 4), previous);
    EXPECT_GT(get32(terminal.data() + 4), get32(reset.data() + 4));
    send(socket, heartbeat(Ping, 123), 2);
    auto pong = read(socket);
    EXPECT_EQ(pong[3], Pong);
    EXPECT_GT(get32(pong.data() + 4), get32(terminal.data() + 4));
    socket.close(boost::beast::websocket::close_code::normal);
    server.stop();
}
}  // namespace
}  // namespace illuminator::server
namespace illuminator::server {
TEST(Wire, FilterRebuildAndSeriesWatermarkDedup) {
    using namespace ws;
    uint64_t time[] = {1000000000000000000ULL, 1000000001000000000ULL},
             values[] = {data::Codec::gauge_bits(1),
                         data::Codec::gauge_bits(2)};
    data::ChunkInput chunks[] = {{1, IL_TYPE_GAUGE, 2, 1, time, values},
                                 {2, IL_TYPE_GAUGE, 2, 1, time, values}};
    Bytes raw(256);
    size_t written = 0;
    ASSERT_TRUE(data::Codec::encode(chunks, 2, data::kBatchFinal, raw.data(),
                                    raw.size(), &written)
                    .ok());
    raw.resize(written);
    auto a = std::make_shared<data::SeriesEntry>();
    a->id = 1;
    a->instance = 7;
    a->value_type = IL_TYPE_GAUGE;
    a->metric = "a";
    auto b = std::make_shared<data::SeriesEntry>(*a);
    b->id = 2;
    b->metric = "b";
    Subscription s;
    s.instances = {7};
    s.metrics = {"a"};
    s.since_ns = time[0];
    std::map<uint32_t, uint64_t> watermarks;
    auto selected = filter(payload(raw), {a, b}, s, &watermarks);
    ASSERT_TRUE(selected.owner);
    data::DecodedBatch decoded;
    ASSERT_TRUE(
        data::Codec::decode(selected.data, selected.size, &decoded).ok());
    ASSERT_EQ(decoded.chunks.size(), 1u);
    EXPECT_EQ(decoded.chunks[0].series_id, 1u);
    EXPECT_EQ(decoded.chunks[0].timestamps.size(), 1u);
    EXPECT_EQ(decoded.flags, data::kBatchFinal);
    EXPECT_FALSE(filter(payload(raw), {a, b}, s, &watermarks).owner);
}
}  // namespace illuminator::server
namespace illuminator::server {
TEST(Wire, PointLimitSplitsWithoutDroppingAndFinalOnlyOnLast) {
    using namespace ws;
    uint64_t times[] = {1000000000, 2000000000, 3000000000, 4000000000,
                        5000000000},
             values[] = {1, 2, 3, 4, 5};
    data::ChunkInput input{1, IL_TYPE_COUNTER, 5, 1, times, values};
    Bytes raw(256);
    size_t written = 0;
    ASSERT_TRUE(data::Codec::encode(&input, 1, data::kBatchFinal, raw.data(),
                                    raw.size(), &written)
                    .ok());
    raw.resize(written);
    auto parts = split(payload(std::move(raw)), 2);
    ASSERT_EQ(parts.size(), 3u);
    size_t count = 0;
    uint64_t last = 0;
    for (size_t n = 0; n < parts.size(); ++n) {
        data::DecodedBatch b;
        ASSERT_TRUE(data::Codec::decode(parts[n].data, parts[n].size, &b).ok());
        size_t points = 0;
        for (const auto& c : b.chunks) {
            points += c.timestamps.size();
            EXPECT_GT(c.timestamps.front(), last);
            last = c.timestamps.back();
        }
        EXPECT_LE(points, 2u);
        count += points;
        EXPECT_EQ(bool(b.flags & data::kBatchFinal), n + 1 == parts.size());
    }
    EXPECT_EQ(count, 5u);
}
}  // namespace illuminator::server
namespace illuminator::server {
namespace {
data::BatchBuilder* retired_test_builder(void* context) noexcept {
    return static_cast<data::BatchBuilder*>(context);
}
struct RetiredPeer : ws::Peer {
    size_t batches = 0, resets = 0;
    void data(ws::Payload, const data::SeriesRegistry::Dictionary&) override {
        ++batches;
    }
    void control(ws::Frame) override {}
    void reset(uint32_t) override { ++resets; }
    void close(uint16_t) override {}
};
}  // namespace
TEST(Wire, RetiredStreamRejectsBatchAlreadyBeingConsumed) {
    data::SeriesRegistry registry;
    auto series = registry.make_instance(7);
    data::BatchPool pool(3, 256);
    std::vector<data::BatchPool::Batch> output;
    data::BatchBuilder builder(
        pool, series, [&](auto batch) { output.push_back(std::move(batch)); });
    il_host_v1 host{};
    host.ctx = &builder;
    data::BatchBuilder::install<retired_test_builder>(host);
    int instance = 0;
    auto emit = [&] {
        data::BatchBuilder::Call call(builder, &instance, {300, 256});
        void* batch = nullptr;
        uint32_t id = 0;
        il_str metric{"retired.gauge", 13};
        ASSERT_EQ(host.batch_begin(host.ctx, &instance, 256, &batch).code,
                  IL_OK);
        ASSERT_EQ(host.batch_series(host.ctx, batch, metric, nullptr, nullptr,
                                    0, IL_TYPE_GAUGE, &id)
                      .code,
                  IL_OK);
        ASSERT_EQ(host.batch_append_gauge(host.ctx, batch, id, 1000, 1).code,
                  IL_OK);
        ASSERT_EQ(host.batch_commit(host.ctx, batch).code, IL_OK);
    };
    ws::Hub hub;
    auto peer = std::make_shared<RetiredPeer>();
    hub.join(peer);
    emit();
    hub.publish(std::make_shared<const data::BatchPool::Batch>(
        std::move(output.back())));
    output.clear();
    ASSERT_EQ(peer->batches, 1u);
    ASSERT_EQ(hub.dictionary().size(), 1u);
    emit();  // Captured by L1 before retirement, published only afterwards.
    hub.erase(7);
    EXPECT_EQ(peer->resets, 1u);
    hub.publish(std::make_shared<const data::BatchPool::Batch>(
        std::move(output.back())));
    EXPECT_EQ(peer->batches, 1u);
    EXPECT_EQ(hub.dropped_retired_batches.load(), 1u);
    EXPECT_TRUE(hub.dictionary().empty());
    EXPECT_TRUE(hub.history().empty());
}
}  // namespace illuminator::server
