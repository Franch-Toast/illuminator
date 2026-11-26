#ifndef ILLUMINATOR_SRC_DATA_SERIES_REGISTRY_H_
#define ILLUMINATOR_SRC_DATA_SERIES_REGISTRY_H_

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "src/core/status.h"

namespace illuminator::data {

using Labels = std::vector<std::pair<std::string, std::string>>;

struct MetricSchema {
    std::string metric;
    std::string unit;
    uint8_t value_type = 0;
    std::vector<double> bucket_bounds;
};

struct SeriesEntry {
    uint32_t id;
    uint32_t instance;
    uint8_t value_type;
    std::string metric;
    std::string unit;
    Labels labels;
    std::vector<double> bucket_bounds;
};

class SeriesRegistry {
    struct State;

   public:
    struct Limits {
        uint32_t max_series_per_instance = 20000;
        uint32_t max_series_total = 200000;
    };
    using Dictionary = std::vector<std::shared_ptr<const SeriesEntry>>;

    class Instance {
       public:
        ~Instance();
        Instance(const Instance&) = delete;
        Instance& operator=(const Instance&) = delete;

        // Registration is single-writer per instance. Readers can hold a
        // dictionary snapshot.
        [[nodiscard]] core::Status series(il_str metric, const il_str* keys,
                                          const il_str* vals, uint32_t count,
                                          uint8_t type, uint32_t* id);
        const SeriesEntry* find(uint32_t id) const noexcept;
        std::shared_ptr<const Dictionary> snapshot() const noexcept;
        uint64_t series_overflow() const noexcept { return overflow_.load(); }
        bool global_limit_reached() const noexcept;
        uint32_t id() const noexcept { return id_; }

       private:
        friend class SeriesRegistry;
        Instance(std::shared_ptr<State> state, uint32_t id,
                 std::vector<MetricSchema> schema);

        std::shared_ptr<State> state_;
        uint32_t id_;
        std::vector<MetricSchema> schema_;
        std::shared_ptr<const Dictionary> entries_ =
            std::make_shared<const Dictionary>();
        std::atomic<uint64_t> overflow_{0};
        std::atomic<bool> global_limit_reached_{false};
    };

    SeriesRegistry();
    explicit SeriesRegistry(Limits limits);

    // The instance stays in the dictionary while batches still reference its
    // IDs.
    std::shared_ptr<Instance> make_instance(
        uint32_t id, std::vector<MetricSchema> schema = {});
    Dictionary snapshot() const;

   private:
    using Instances = std::vector<std::weak_ptr<Instance>>;
    std::shared_ptr<State> state_;
    std::mutex instances_mutex_;
    std::shared_ptr<const Instances> instances_ =
        std::make_shared<const Instances>();
};

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_SERIES_REGISTRY_H_
