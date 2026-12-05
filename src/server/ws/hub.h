#pragma once
#include "src/server/ws/frames.h"
#include "src/runtime/publication.h"
#include <deque>
#include <mutex>
#include <atomic>
namespace illuminator::server::ws {
class Peer {
   public:
    virtual ~Peer() = default;
    virtual void data(Payload, const data::SeriesRegistry::Dictionary&) = 0;
    virtual void control(Frame) = 0;
    virtual void reset(uint32_t reason) = 0;
    virtual void close(uint16_t code) = 0;
};
class Hub : public runtime::Publication {
   public:
    struct Options {
        size_t queue_bytes = 4 * 1024 * 1024, queue_frames = 2000;
        size_t history_bytes = 32 * 1024 * 1024, history_frames = 2048;
    };
    Hub();
    explicit Hub(Options options);
    void join(const std::shared_ptr<Peer>&);
    void publish(std::shared_ptr<const data::BatchPool::Batch> batch) override;
    void control(Frame frame);
    void erase(uint32_t instance) override;
    void event(uint8_t severity, uint32_t instance, uint64_t timestamp,
               const std::string& code, const std::string& message) override;
    runtime::PublicationStats stats() const override;
    data::SeriesRegistry::Dictionary dictionary() const;
    std::vector<Payload> history() const;
    void shutdown();
    size_t clients() const;
    const Options options;
    std::atomic<uint64_t> dropped_data_frames{0}, dropped_history_frames{0},
        dropped_control_frames{0}, dropped_retired_batches{0};

   private:
    struct History {
        Payload payload;
        uint32_t instance;
    };
    std::vector<std::shared_ptr<Peer>> peers() const;
    // Serializes retirement notifications against publication; no native or
    // retention work runs under this short gate.
    std::mutex publication_mutex_;
    mutable std::mutex mutex_;
    mutable std::vector<std::weak_ptr<Peer>> peers_;
    std::map<uint32_t, std::shared_ptr<const data::SeriesEntry>> dictionary_;
    std::deque<History> history_;
    std::set<uint32_t> retired_;
    size_t history_bytes_ = 0;
};
}  // namespace illuminator::server::ws
