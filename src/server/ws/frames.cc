#include "src/server/ws/frames.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
namespace illuminator::server::ws {
void u16(Bytes& b, uint16_t v) {
    b.push_back(v);
    b.push_back(v >> 8);
}
void u32(Bytes& b, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(v >> (8 * i));
}
void u64(Bytes& b, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        b.push_back(v >> (8 * i));
}
void str(Bytes& b, const std::string& s) {
    if (s.size() > 65535)
        throw std::length_error("wire string too long");
    u16(b, s.size());
    b.insert(b.end(), s.begin(), s.end());
}
uint16_t get16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}
uint32_t get32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
        v |= uint32_t(p[i]) << (8 * i);
    return v;
}
uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v |= uint64_t(p[i]) << (8 * i);
    return v;
}
Payload payload(Bytes b) {
    auto owner = std::make_shared<const Bytes>(std::move(b));
    return {owner, owner->data(), owner->size()};
}
Payload payload(std::shared_ptr<const data::BatchPool::Batch> batch) {
    return {batch, batch->data(), batch->size()};
}
std::array<uint8_t, 16> header(const Frame& f, uint32_t seq) {
    Bytes b;
    u16(b, 0x4c49);
    b.push_back(2);
    b.push_back(f.type);
    u32(b, seq);
    u32(b, f.payload.size);
    u32(b, f.flags);
    std::array<uint8_t, 16> out{};
    std::copy(b.begin(), b.end(), out.begin());
    return out;
}
Frame hello(uint64_t session, uint64_t time) {
    Bytes b;
    u16(b, 2);
    u16(b, 0);
    u64(b, session);
    u64(b, time);
    u32(b, 0);
    u32(b, 5000);
    return {Hello, 0, payload(std::move(b))};
}
Frame dictionary(const data::SeriesRegistry::Dictionary& entries, bool more) {
    Bytes b;
    u32(b, entries.size());
    for (const auto& e : entries) {
        u32(b, e->id);
        u32(b, e->instance);
        b.push_back(e->value_type);
        b.push_back(0);
        str(b, e->metric);
        str(b, e->unit);
        u16(b, e->labels.size());
        for (const auto& [k, v] : e->labels) {
            str(b, k);
            str(b, v);
        }
    }
    return {Dict, more ? 2u : 0u, payload(std::move(b))};
}
Frame heartbeat(uint8_t type, uint64_t time) {
    Bytes b;
    u64(b, time);
    return {type, 0, payload(std::move(b))};
}
Frame event(uint8_t sev, uint32_t id, uint64_t time, const std::string& code,
            const std::string& message) {
    Bytes b;
    b.push_back(sev);
    b.resize(4);
    u32(b, id);
    u64(b, time);
    str(b, code);
    str(b, message);
    return {Event, 0, payload(std::move(b))};
}
Frame resync(uint32_t reason, uint64_t last, uint32_t dropped) {
    Bytes b;
    u32(b, reason);
    u64(b, last);
    u32(b, dropped);
    return {Resync, 0, payload(std::move(b))};
}
bool parse_subscription(const uint8_t* p, size_t n, Subscription* out) {
    size_t at = 0;
    auto take = [&](size_t bytes) {
        if (bytes > n - at)
            throw std::out_of_range("short subscribe");
        auto start = at;
        at += bytes;
        return p + start;
    };
    try {
        Subscription s;
        auto count = get32(take(4));
        if (count > 256)
            return false;
        while (count--)
            s.instances.insert(get32(take(4)));
        count = get32(take(4));
        if (count > 4096)
            return false;
        while (count--) {
            auto len = get16(take(2));
            auto text = take(len);
            s.metrics.insert(
                std::string(reinterpret_cast<const char*>(text), len));
        }
        s.cadence_ms = std::max(1000u, get32(take(4)));
        s.max_points = std::min(2000u, get32(take(4)));
        if (!s.max_points)
            s.max_points = 2000;
        s.since_ns = get64(take(8));
        if (at != n)
            return false;
        *out = std::move(s);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}
Payload filter(const Payload& p, const data::SeriesRegistry::Dictionary& dict,
               const Subscription& s,
               std::map<uint32_t, uint64_t>* watermarks) {
    data::DecodedBatch decoded;
    if (!data::Codec::decode(p.data, p.size, &decoded).ok())
        return {};
    std::map<uint32_t, const data::SeriesEntry*> entries;
    for (const auto& e : dict)
        entries[e->id] = e.get();
    bool changed = false;
    std::vector<data::DecodedChunk> chunks;
    for (auto& c : decoded.chunks) {
        auto it = entries.find(c.series_id);
        if (it == entries.end() || !s.instances.count(it->second->instance) ||
            (!s.metrics.empty() && !s.metrics.count(it->second->metric))) {
            changed = true;
            continue;
        }
        auto since = std::max(s.since_ns, (*watermarks)[c.series_id]);
        auto begin =
            std::upper_bound(c.timestamps.begin(), c.timestamps.end(), since);
        size_t skip = begin - c.timestamps.begin();
        // since=0 means live from now; dedup still uses per-series watermarks.
        if (skip) {
            changed = true;
            c.timestamps.erase(c.timestamps.begin(), begin);
            c.values.erase(c.values.begin(),
                           c.values.begin() + skip * c.value_words);
        }
        if (c.timestamps.empty())
            continue;
        (*watermarks)[c.series_id] = c.timestamps.back();
        chunks.push_back(std::move(c));
    }
    if (chunks.empty())
        return {};
    if (!changed)
        return p;
    std::vector<data::ChunkInput> input;
    for (const auto& c : chunks)
        input.push_back({c.series_id, c.value_type,
                         uint32_t(c.timestamps.size()), c.value_words,
                         c.timestamps.data(), c.values.data(), c.encoding});
    Bytes out(p.size);
    size_t written = 0;
    if (!data::Codec::encode(input.data(), input.size(), decoded.flags,
                             out.data(), out.size(), &written)
             .ok())
        return {};
    out.resize(written);
    return payload(std::move(out));
}
}  // namespace illuminator::server::ws
namespace illuminator::server::ws {
std::vector<Payload> split(const Payload& p, uint32_t max_points) {
    data::DecodedBatch batch;
    if (!max_points || !data::Codec::decode(p.data, p.size, &batch).ok())
        return {};
    size_t total = 0;
    for (const auto& c : batch.chunks)
        total += c.timestamps.size();
    if (total <= max_points)
        return {p};
    std::vector<Payload> out;
    std::vector<data::ChunkInput> inputs;
    size_t points = 0, emitted = 0;
    auto flush = [&] {
        if (inputs.empty())
            return;
        Bytes bytes(p.size + 32);
        size_t written = 0;
        const auto flags = emitted + points == total
                               ? batch.flags
                               : batch.flags & ~data::kBatchFinal;
        if (data::Codec::encode(inputs.data(), inputs.size(), flags,
                                bytes.data(), bytes.size(), &written)
                .ok()) {
            bytes.resize(written);
            out.push_back(payload(std::move(bytes)));
        }
        emitted += points;
        inputs.clear();
        points = 0;
    };
    for (const auto& c : batch.chunks)
        for (size_t start = 0; start < c.timestamps.size();) {
            const auto count = std::min<size_t>(max_points - points,
                                                c.timestamps.size() - start);
            inputs.push_back({c.series_id, c.value_type, uint32_t(count),
                              c.value_words, c.timestamps.data() + start,
                              c.values.data() + start * c.value_words,
                              c.encoding});
            start += count;
            points += count;
            if (points == max_points)
                flush();
        }
    flush();
    return out;
}
}  // namespace illuminator::server::ws
