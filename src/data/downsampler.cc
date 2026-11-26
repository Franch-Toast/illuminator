#include "src/data/downsampler.h"

#include <algorithm>

namespace illuminator::data {

std::vector<RollupPoint> Downsampler::sample(
    const std::vector<NumericPoint>& points, uint64_t from, uint64_t to,
    uint64_t step, size_t max_points) {
    if (!max_points || to < from)
        return {};
    auto first = std::lower_bound(
        points.begin(), points.end(), from,
        [](const auto& point, uint64_t t) { return point.ts_ns < t; });
    const auto end = std::upper_bound(
        first, points.end(), to,
        [](uint64_t t, const auto& point) { return t < point.ts_ns; });
    const bool reduce = static_cast<size_t>(end - first) > max_points;
    const auto span = to - from;
    step = std::max(uint64_t{1}, step);
    const auto width = reduce ? std::max(step, span / max_points) : uint64_t{1};
    const auto remainder = width % step;
    const auto rounding = remainder >= step - remainder &&
                                  width <= UINT64_MAX - (step - remainder)
                              ? step - remainder
                              : uint64_t{0};
    const auto bucket_width = width - remainder + rounding;

    std::vector<RollupPoint> result;
    for (; first != end; ++first) {
        if (!reduce) {
            result.push_back({first->ts_ns, {}, {}});
        } else {
            const auto distance = first->ts_ns - from;
            const auto bucket =
                std::min<uint64_t>(distance / bucket_width, max_points - 1);
            const auto t = from + bucket * bucket_width;
            if (result.empty() || result.back().ts_ns != t)
                result.push_back({t, {}, {}});
        }
        result.back().numeric.add(first->value);
    }
    return result;
}

}  // namespace illuminator::data
