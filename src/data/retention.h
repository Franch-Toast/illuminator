#ifndef ILLUMINATOR_SRC_DATA_RETENTION_H_
#define ILLUMINATOR_SRC_DATA_RETENTION_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace illuminator::data {

// Single-owner ring. Query copies preserve chronological insertion order.
template <typename Point>
class Retention {
   public:
    explicit Retention(size_t capacity = 600) : capacity_(capacity) {}

    void push(Point point) {
        if (!capacity_)
            return;
        if (points_.size() < capacity_) {
            points_.push_back(std::move(point));
            return;
        }
        points_[next_] = std::move(point);
        next_ = (next_ + 1) % capacity_;
    }

    std::vector<Point> range(uint64_t from = 0,
                             uint64_t to = UINT64_MAX) const {
        std::vector<Point> result;
        for (size_t i = 0; i < points_.size(); ++i) {
            const auto& point = points_[(next_ + i) % points_.size()];
            if (point.ts_ns >= from && point.ts_ns <= to)
                result.push_back(point);
        }
        return result;
    }

   private:
    size_t capacity_;
    size_t next_ = 0;
    std::vector<Point> points_;
};

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_RETENTION_H_
