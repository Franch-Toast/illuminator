#include "src/server/ws/hub.h"
namespace illuminator::server::ws {
Hub::Hub() : Hub(Options{}) {}
Hub::Hub(Options o) : options(o) {}
void Hub::join(const std::shared_ptr<Peer>& peer) {
    std::lock_guard<std::mutex> l(mutex_);
    peers_.push_back(peer);
}
std::vector<std::shared_ptr<Peer>> Hub::peers() const {
    std::lock_guard<std::mutex> l(mutex_);
    std::vector<std::shared_ptr<Peer>> out;
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (auto p = it->lock()) {
            out.push_back(p);
            ++it;
        } else
            it = peers_.erase(it);
    }
    return out;
}
size_t Hub::clients() const {
    return peers().size();
}
runtime::PublicationStats Hub::stats() const {
    return {clients(), dropped_data_frames.load(),
            dropped_history_frames.load(), dropped_control_frames.load(),
            dropped_retired_batches.load()};
}
void Hub::event(uint8_t severity, uint32_t instance, uint64_t timestamp,
                const std::string& code, const std::string& message) {
    control(ws::event(severity, instance, timestamp, code, message));
}
void Hub::publish(std::shared_ptr<const data::BatchPool::Batch> batch) {
    const auto dict = batch->series().snapshot();
    auto copy = payload(Bytes(batch->data(), batch->data() + batch->size()));
    std::lock_guard<std::mutex> publish(publication_mutex_);
    {
        std::lock_guard<std::mutex> l(mutex_);
        if (retired_.count(batch->series().id())) {
            ++dropped_retired_batches;
            return;
        }
        for (const auto& e : *dict)
            dictionary_[e->id] = e;
        history_.push_back({copy, batch->series().id()});
        history_bytes_ += copy.size;
        while (history_bytes_ > options.history_bytes ||
               history_.size() > options.history_frames) {
            history_bytes_ -= history_.front().payload.size;
            history_.pop_front();
            ++dropped_history_frames;
        }
    }
    const auto live = payload(std::move(batch));
    for (const auto& p : peers())
        p->data(live, *dict);
}
void Hub::control(Frame f) {
    for (const auto& p : peers())
        p->control(f);
}
void Hub::erase(uint32_t id) {
    std::lock_guard<std::mutex> publish(publication_mutex_);
    {
        std::lock_guard<std::mutex> l(mutex_);
        retired_.insert(id);
        for (auto it = dictionary_.begin(); it != dictionary_.end();)
            if (it->second->instance == id)
                it = dictionary_.erase(it);
            else
                ++it;
        for (auto it = history_.begin(); it != history_.end();)
            if (it->instance == id) {
                history_bytes_ -= it->payload.size;
                it = history_.erase(it);
            } else
                ++it;
    }
    for (const auto& p : peers())
        p->reset(4);
}
data::SeriesRegistry::Dictionary Hub::dictionary() const {
    std::lock_guard<std::mutex> l(mutex_);
    data::SeriesRegistry::Dictionary out;
    for (const auto& [id, e] : dictionary_)
        out.push_back(e);
    return out;
}
std::vector<Payload> Hub::history() const {
    std::lock_guard<std::mutex> l(mutex_);
    std::vector<Payload> out;
    for (const auto& h : history_)
        out.push_back(h.payload);
    return out;
}
void Hub::shutdown() {
    for (const auto& p : peers())
        p->close(1001);
}
}  // namespace illuminator::server::ws
