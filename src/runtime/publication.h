#pragma once

#include "src/data/batch_builder.h"
#include <string>

namespace illuminator::runtime {

struct PublicationStats {
    size_t clients = 0;
    uint64_t dropped_data = 0, dropped_history = 0, dropped_control = 0,
             dropped_retired = 0;
};

// 数据面交付已封装的批次与领域事件，传输层负责序列化和订阅。
class Publication {
   public:
    virtual ~Publication() = default;
    virtual void publish(std::shared_ptr<const data::BatchPool::Batch>) = 0;
    virtual void erase(uint32_t stream_id) = 0;
    virtual void event(uint8_t severity, uint32_t stream_id, uint64_t epoch_ns,
                       const std::string& code, const std::string& message) = 0;
    virtual PublicationStats stats() const = 0;
};

}  // namespace illuminator::runtime
