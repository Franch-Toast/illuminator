#ifndef ILLUMINATOR_SRC_DATA_CODEC_H_
#define ILLUMINATOR_SRC_DATA_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "src/core/status.h"

namespace illuminator::data {

constexpr size_t kBatchHeaderBytes = 32;
constexpr size_t kChunkHeaderBytes = 16;
constexpr uint32_t kBatchDropped = 1;
constexpr uint32_t kBatchFinal = 2;

enum class TimestampEncoding : uint8_t { kDeltaUs = 0, kAbsoluteNs = 1 };

struct ChunkInput {
    uint32_t series_id;
    uint8_t value_type;
    uint32_t count;
    uint32_t value_words;
    const uint64_t* timestamps;
    // Counter and histogram are integer words. Gauge words hold the IEEE-754
    // bit pattern.
    const uint64_t* values;
    TimestampEncoding encoding = TimestampEncoding::kDeltaUs;
};

struct DecodedChunk {
    uint32_t series_id;
    uint8_t value_type;
    uint32_t value_words;
    TimestampEncoding encoding;
    std::vector<uint64_t> timestamps;
    std::vector<uint64_t> values;
};

struct DecodedBatch {
    uint64_t base_ts_ns = 0;
    uint32_t flags = 0;
    std::vector<DecodedChunk> chunks;
};

class Codec {
   public:
    // 在发布前就地平移已通过 decode 校验的批次，保留相对时间差。
    static void translate_timestamps(uint8_t* bytes, size_t size,
                                     uint64_t source_anchor,
                                     uint64_t target_anchor) noexcept;
    static uint64_t translate_timestamp(uint64_t timestamp,
                                        uint64_t source_anchor,
                                        uint64_t target_anchor) noexcept;
    static uint64_t gauge_bits(double value) noexcept;
    static double gauge_value(uint64_t bits) noexcept;

    static uint64_t chunk_bytes(uint32_t count, uint32_t value_words,
                                TimestampEncoding encoding) noexcept;

    // Encodes directly into caller-owned storage. The batch becomes visible
    // only on success.
    [[nodiscard]] static core::Status encode(const ChunkInput* chunks,
                                             size_t count, uint32_t flags,
                                             uint8_t* output, size_t capacity,
                                             size_t* written) noexcept;
    [[nodiscard]] static core::Status decode(const uint8_t* input, size_t size,
                                             DecodedBatch* result);
};

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_CODEC_H_
