#include "src/data/codec.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace illuminator::data {
namespace {

constexpr uint32_t kMagic = 0x31424c49;
constexpr uint16_t kVersion = 1;
constexpr uint16_t kMetrics = 1;
constexpr uint64_t kNsPerUs = 1000;
using core::Status;
using core::StatusCode;

constexpr uint64_t align8(uint64_t size) {
    return (size + 7) & ~uint64_t{7};
}

template <typename T>
void put(uint8_t* output, T value) noexcept {
    for (size_t i = 0; i < sizeof(T); ++i)
        output[i] = static_cast<uint8_t>(value >> (8 * i));
}

template <typename T>
T get(const uint8_t* input) noexcept {
    uint64_t value = 0;
    for (size_t i = 0; i < sizeof(T); ++i)
        value |= uint64_t{input[i]} << (8 * i);
    return static_cast<T>(value);
}

bool valid_value(uint8_t type, uint32_t words) {
    return (type == IL_TYPE_COUNTER || type == IL_TYPE_GAUGE)
               ? words == 1
               : type == IL_TYPE_HISTOGRAM && words > 0;
}

bool valid_encoding(TimestampEncoding encoding) {
    return encoding == TimestampEncoding::kDeltaUs ||
           encoding == TimestampEncoding::kAbsoluteNs;
}

uint64_t timestamp_width(TimestampEncoding encoding) {
    return encoding == TimestampEncoding::kDeltaUs ? 4 : 8;
}

Status invalid(const char* message) {
    return Status::Error(StatusCode::kInvalidArgument, message);
}

}  // namespace

uint64_t Codec::translate_timestamp(uint64_t timestamp, uint64_t source,
                                    uint64_t target) noexcept {
    if (timestamp >= source)
        return target + std::min(timestamp - source, UINT64_MAX - target);
    return target - std::min(source - timestamp, target);
}

void Codec::translate_timestamps(uint8_t* bytes, size_t size, uint64_t source,
                                 uint64_t target) noexcept {
    if (!bytes || size < kBatchHeaderBytes)
        return;
    put(bytes + 16,
        translate_timestamp(get<uint64_t>(bytes + 16), source, target));
    size_t at = kBatchHeaderBytes;
    for (uint32_t n = 0;
         n < get<uint32_t>(bytes + 8) && size - at >= kChunkHeaderBytes; ++n) {
        const auto count = get<uint32_t>(bytes + at + 4);
        const auto extent = get<uint32_t>(bytes + at + 8);
        if (extent < kChunkHeaderBytes || extent > size - at)
            return;
        if (bytes[at + 12] == uint8_t(TimestampEncoding::kAbsoluteNs)) {
            if (count > (extent - kChunkHeaderBytes) / sizeof(uint64_t))
                return;
            auto* timestamps = bytes + at + kChunkHeaderBytes;
            for (uint32_t j = 0; j < count; ++j, timestamps += sizeof(uint64_t))
                put(timestamps, translate_timestamp(get<uint64_t>(timestamps),
                                                    source, target));
        }
        at += extent;
    }
}

uint64_t Codec::gauge_bits(double value) noexcept {
    static_assert(sizeof(double) == 8 &&
                  std::numeric_limits<double>::is_iec559);
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double Codec::gauge_value(uint64_t bits) noexcept {
    double value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint64_t Codec::chunk_bytes(uint32_t count, uint32_t value_words,
                            TimestampEncoding encoding) noexcept {
    const uint64_t words = uint64_t{count} * value_words;
    if (words > UINT32_MAX / 8)
        return UINT64_MAX;
    return kChunkHeaderBytes + align8(count * timestamp_width(encoding)) +
           words * 8;
}

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-011-series-dictionary-columnar-data.md
Status Codec::encode(const ChunkInput* chunks, size_t count, uint32_t flags,
                     uint8_t* output, size_t capacity,
                     size_t* written) noexcept {
    if ((count && !chunks) || count > UINT32_MAX || !output || !written ||
        (flags & ~(kBatchDropped | kBatchFinal))) {
        return invalid("invalid batch");
    }
    uint64_t size = kBatchHeaderBytes;
    uint64_t base = count ? UINT64_MAX : 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& chunk = chunks[i];
        if (!chunk.series_id || !chunk.count || !chunk.timestamps ||
            !chunk.values ||
            !valid_value(chunk.value_type, chunk.value_words) ||
            !valid_encoding(chunk.encoding)) {
            return invalid("invalid chunk");
        }
        const auto bytes =
            chunk_bytes(chunk.count, chunk.value_words, chunk.encoding);
        if (bytes > UINT32_MAX ||
            size + bytes - kBatchHeaderBytes > UINT32_MAX) {
            return invalid("batch length exceeds wire format");
        }
        size += bytes;
        base = std::min(base, chunk.timestamps[0]);
    }
    if (size > capacity)
        return Status::Error(StatusCode::kBackpressure, "batch buffer is full");

    put(output, kMagic);
    put(output + 4, kVersion);
    put(output + 6, kMetrics);
    put(output + 8, static_cast<uint32_t>(count));
    put(output + 12, static_cast<uint32_t>(size - kBatchHeaderBytes));
    put(output + 16, base);
    put(output + 24, flags);
    put(output + 28, uint32_t{0});
    size_t offset = kBatchHeaderBytes;
    for (size_t i = 0; i < count; ++i) {
        const auto& chunk = chunks[i];
        const auto bytes =
            chunk_bytes(chunk.count, chunk.value_words, chunk.encoding);
        auto* header = output + offset;
        put(header, chunk.series_id);
        put(header + 4, chunk.count);
        put(header + 8, static_cast<uint32_t>(bytes));
        header[12] = static_cast<uint8_t>(chunk.encoding);
        header[13] = chunk.value_type;
        put(header + 14, uint16_t{0});
        auto* ts = header + kChunkHeaderBytes;
        const auto ts_bytes = chunk.count * timestamp_width(chunk.encoding);
        for (uint32_t j = 0; j < chunk.count; ++j) {
            const auto timestamp = chunk.timestamps[j];
            if (timestamp < base ||
                (j && timestamp < chunk.timestamps[j - 1])) {
                return invalid("chunk timestamps out of order");
            }
            if (chunk.encoding == TimestampEncoding::kDeltaUs) {
                const auto delta = (timestamp - base) / kNsPerUs;
                if (delta > UINT32_MAX)
                    return invalid("delta timestamp exceeds wire range");
                put(ts + 4 * size_t{j}, static_cast<uint32_t>(delta));
            } else {
                put(ts + 8 * size_t{j}, timestamp);
            }
        }
        std::fill(ts + ts_bytes, ts + align8(ts_bytes), uint8_t{0});
        auto* values = ts + align8(ts_bytes);
        for (uint64_t j = 0; j < uint64_t{chunk.count} * chunk.value_words;
             ++j) {
            put(values + 8 * j, chunk.values[j]);
        }
        offset += bytes;
    }
    *written = size;
    return Status::Ok();
}

Status Codec::decode(const uint8_t* input, size_t size, DecodedBatch* result) {
    if (!input || !result || size < kBatchHeaderBytes ||
        get<uint32_t>(input) != kMagic ||
        get<uint16_t>(input + 4) != kVersion ||
        get<uint16_t>(input + 6) != kMetrics ||
        get<uint32_t>(input + 12) != size - kBatchHeaderBytes ||
        get<uint32_t>(input + 28)) {
        return invalid("invalid batch header");
    }
    DecodedBatch batch;
    batch.base_ts_ns = get<uint64_t>(input + 16);
    batch.flags = get<uint32_t>(input + 24);
    const auto count = get<uint32_t>(input + 8);
    if ((batch.flags & ~(kBatchDropped | kBatchFinal)) ||
        count > (size - kBatchHeaderBytes) / kChunkHeaderBytes) {
        return invalid("invalid batch flags or count");
    }

    size_t offset = kBatchHeaderBytes;
    uint64_t first_ts = UINT64_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        if (size - offset < kChunkHeaderBytes)
            return invalid("truncated chunk header");
        const auto* header = input + offset;
        const auto series = get<uint32_t>(header);
        const auto points = get<uint32_t>(header + 4);
        const auto bytes = get<uint32_t>(header + 8);
        const auto encoding = static_cast<TimestampEncoding>(header[12]);
        const auto type = header[13];
        if (!series || !points || !valid_encoding(encoding) ||
            get<uint16_t>(header + 14) || bytes > size - offset || bytes % 8) {
            return invalid("invalid chunk header");
        }
        const auto ts_bytes = points * timestamp_width(encoding);
        const auto values_offset = kChunkHeaderBytes + align8(ts_bytes);
        const auto point_width = uint64_t{points} * 8;
        if (values_offset > bytes || (bytes - values_offset) % point_width) {
            return invalid("invalid chunk length");
        }
        const auto words =
            static_cast<uint32_t>((bytes - values_offset) / point_width);
        if (!valid_value(type, words))
            return invalid("invalid chunk value type or width");
        const auto* ts = header + kChunkHeaderBytes;
        if (!std::all_of(ts + ts_bytes, header + values_offset,
                         [](uint8_t x) { return x == 0; })) {
            return invalid("invalid chunk padding");
        }

        DecodedChunk chunk{series, type, words, encoding, {}, {}};
        for (uint32_t j = 0; j < points; ++j) {
            uint64_t timestamp;
            if (encoding == TimestampEncoding::kDeltaUs) {
                const auto delta = get<uint32_t>(ts + 4 * size_t{j}) * kNsPerUs;
                if (delta > UINT64_MAX - batch.base_ts_ns)
                    return invalid("timestamp overflow");
                timestamp = batch.base_ts_ns + delta;
            } else {
                timestamp = get<uint64_t>(ts + 8 * size_t{j});
            }
            if (timestamp < batch.base_ts_ns ||
                (j && timestamp < chunk.timestamps.back())) {
                return invalid("chunk timestamps out of order");
            }
            chunk.timestamps.push_back(timestamp);
        }
        first_ts = std::min(first_ts, chunk.timestamps.front());
        const auto* values = header + values_offset;
        for (uint64_t j = 0; j < uint64_t{points} * words; ++j) {
            chunk.values.push_back(get<uint64_t>(values + j * 8));
        }
        batch.chunks.push_back(std::move(chunk));
        offset += bytes;
    }
    if (offset != size || batch.base_ts_ns != (count ? first_ts : 0)) {
        return invalid("invalid batch extent or base timestamp");
    }
    *result = std::move(batch);
    return Status::Ok();
}

}  // namespace illuminator::data
