#ifndef ILLUMINATOR_SRC_DATA_DOWNSAMPLER_H_
#define ILLUMINATOR_SRC_DATA_DOWNSAMPLER_H_

#include "src/data/aggregator.h"

namespace illuminator::data {

class Downsampler {
   public:
    // Input must be ordered by timestamp. Only nonempty buckets are returned.
    static std::vector<RollupPoint> sample(
        const std::vector<NumericPoint>& points, uint64_t from, uint64_t to,
        uint64_t step_ns, size_t max_points = 2000);
};

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_DOWNSAMPLER_H_
