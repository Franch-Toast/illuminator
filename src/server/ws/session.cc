#include "src/server/ws/session.h"
#include "src/control/json_util.h"
#include <boost/beast/websocket.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/post.hpp>
#include <optional>
namespace illuminator::server::ws {
using control::epoch_ns;
using control::steady_ns;
int Outbox::push(Frame f) {
    int drops = 0;
    while (bytes_ + f.payload.size + 16 > max_bytes_ ||
           queue_.size() >= max_frames_) {
        auto it =
            std::find_if(queue_.begin(), queue_.end(),
                         [](const Frame& item) { return item.type == Data; });
        if (it == queue_.end())
            return f.type == Data ? drops + 1 : -1;
        bytes_ -= it->payload.size + 16;
        queue_.erase(it);
        ++drops;
    }
    bytes_ += f.payload.size + 16;
    queue_.push_back(std::move(f));
    return drops;
}
size_t Outbox::discard_data() {
    size_t n = 0;
    for (auto it = queue_.begin(); it != queue_.end();)
        if (it->type == Data) {
            bytes_ -= it->payload.size + 16;
            it = queue_.erase(it);
            ++n;
        } else
            ++it;
    return n;
}
Frame Outbox::pop() {
    auto f = std::move(queue_.front());
    queue_.pop_front();
    bytes_ -= f.payload.size + 16;
    return f;
}
bool heartbeat_expired(uint64_t now, uint64_t last) {
    return now >= last && now - last >= 15000000000ULL;
}
namespace {
namespace beast = boost::beast;
namespace net = boost::asio;
namespace websocket = beast::websocket;
class Session : public Peer, public std::enable_shared_from_this<Session> {
    websocket::stream<beast::tcp_stream> socket_;
    net::steady_timer heartbeat_;
    net::steady_timer cadence_;
    beast::flat_buffer read_buffer_;
    Hub& hub_;
    Outbox out_, pending_data_;
    std::optional<Frame> current_;
    std::array<uint8_t, 16> header_{};
    uint32_t seq_ = 0, reset_reason_ = 0, dropped_ = 0;
    uint64_t last_pong_ = steady_ns(), last_flush_ = steady_ns(),
             overflow_since_ = 0;
    uint32_t overflow_count_ = 0;
    bool subscribed_ = false, dict_done_ = false, closing_ = false,
         building_dictionary_ = false, close_started_ = false;
    uint16_t close_code_ = 1000;
    Subscription subscription_;
    std::optional<Subscription> pending_subscription_;
    std::set<uint32_t> known_;
    std::map<uint32_t, uint64_t> watermarks_;
    // Bound the cross-thread mailbox as well as the strand's wire queue. A
    // single scheduled drain prevents an unbounded asio::post backlog.
    struct Incoming {
        Frame frame;
        data::SeriesRegistry::Dictionary dict;
    };
    std::mutex inbox_mutex_;
    std::deque<Incoming> inbox_;
    size_t inbox_bytes_ = 0;
    bool drain_posted_ = false;
    uint32_t inbox_reset_ = 0;
    bool inbox_close_ = false;

   public:
    Session(beast::tcp_stream stream, Hub& hub)
        : socket_(std::move(stream)),
          heartbeat_(socket_.get_executor()),
          cadence_(socket_.get_executor()),
          hub_(hub),
          out_(hub.options.queue_bytes, hub.options.queue_frames),
          pending_data_(hub.options.queue_bytes, hub.options.queue_frames) {}
    void accept(beast::http::request<beast::http::string_body> req) {
        socket_.set_option(websocket::stream_base::timeout::suggested(
            beast::role_type::server));
        socket_.read_message_max(1024 * 1024);
        socket_.binary(true);
        socket_.async_accept(req,
                             [self = shared_from_this()](beast::error_code ec) {
                                 if (ec)
                                     return;
                                 self->hub_.join(self);
                                 self->enqueue(hello(epoch_ns(), epoch_ns()));
                                 self->full_dictionary();
                                 self->read();
                                 self->heartbeat();
                                 self->cadence();
                             });
    }
    void data(Payload p, const data::SeriesRegistry::Dictionary& d) override {
        incoming({Data, uint32_t(p.size >= 28 ? get32(p.data + 24) & 3 : 0), p},
                 d);
    }
    void control(Frame f) override { incoming(std::move(f), {}); }
    void reset(uint32_t reason) override {
        std::lock_guard<std::mutex> l(inbox_mutex_);
        inbox_reset_ = reason;
        schedule_drain();
    }
    void close(uint16_t code) override {
        net::post(socket_.get_executor(), [self = shared_from_this(), code] {
            self->closing_ = true;
            self->close_code_ = code;
            self->subscribed_ = false;
            self->hub_.dropped_data_frames += self->out_.discard_data();
            self->write();
        });
    }

   private:
    void schedule_drain() {
        if (drain_posted_)
            return;
        drain_posted_ = true;
        net::post(socket_.get_executor(),
                  [self = shared_from_this()] { self->drain(); });
    }
    void incoming(Frame f, const data::SeriesRegistry::Dictionary& d) {
        std::lock_guard<std::mutex> l(inbox_mutex_);
        while (inbox_bytes_ + f.payload.size + 16 > hub_.options.queue_bytes ||
               inbox_.size() >= hub_.options.queue_frames) {
            auto it = std::find_if(
                inbox_.begin(), inbox_.end(),
                [](const Incoming& in) { return in.frame.type == Data; });
            if (it == inbox_.end()) {
                if (f.type == Data) {
                    ++hub_.dropped_data_frames;
                    inbox_reset_ = 2;
                } else {
                    ++hub_.dropped_control_frames;
                    inbox_close_ = true;
                }
                schedule_drain();
                return;
            }
            inbox_bytes_ -= it->frame.payload.size + 16;
            inbox_.erase(it);
            ++hub_.dropped_data_frames;
            inbox_reset_ = 2;
        }
        inbox_bytes_ += f.payload.size + 16;
        inbox_.push_back({std::move(f), d});
        schedule_drain();
    }
    void drain() {
        std::deque<Incoming> items;
        uint32_t reason;
        bool close;
        {
            std::lock_guard<std::mutex> l(inbox_mutex_);
            items.swap(inbox_);
            inbox_bytes_ = 0;
            drain_posted_ = false;
            reason = std::exchange(inbox_reset_, 0);
            close = std::exchange(inbox_close_, false);
        }
        if (close) {
            closing_ = true;
            close_code_ = 1008;
        }
        if (reason)
            request_reset(reason);
        for (auto& in : items) {
            if (in.frame.type == Data) {
                if (!reason && subscribed_) {
                    const auto drops = pending_data_.push(std::move(in.frame));
                    if (drops > 0) {
                        dropped_ += drops;
                        hub_.dropped_data_frames += drops;
                        request_reset(2);
                    }
                } else if (reason)
                    ++hub_.dropped_data_frames;
            } else
                enqueue(std::move(in.frame));
        }
        write();
    }
    void enqueue(Frame f) {
        if (closing_)
            return;
        auto drops = out_.push(std::move(f));
        if (drops < 0) {
            closing_ = true;
            close_code_ = 1008;
            ++hub_.dropped_control_frames;
        } else if (drops) {
            dropped_ += drops;
            hub_.dropped_data_frames += drops;
            request_reset(2);
        }
        if (!building_dictionary_)
            write();
    }
    void request_reset(uint32_t reason) {
        subscribed_ = false;
        dict_done_ = false;
        pending_subscription_.reset();
        if (reason == 2) {
            const auto now = steady_ns();
            if (now - overflow_since_ > 15000000000ULL) {
                overflow_since_ = now;
                overflow_count_ = 0;
            }
            if (++overflow_count_ >= 4) {
                closing_ = true;
                close_code_ = 1008;
            }
        }
        reset_reason_ = reason;
        const auto n = out_.discard_data() + pending_data_.discard_data();
        dropped_ += n;
        hub_.dropped_data_frames += n;
        if (!building_dictionary_)
            write();
    }
    // Note:.agents/notes/implemented/architecture/2026-11-26-adr-011-series-dictionary-columnar-data.md
    void full_dictionary() {
        building_dictionary_ = true;
        known_.clear();
        watermarks_.clear();
        dict_done_ = false;
        const auto dict = hub_.dictionary();
        data::SeriesRegistry::Dictionary part;
        for (const auto& e : dict) {
            known_.insert(e->id);
            part.push_back(e);
            if (part.size() == 128) {
                enqueue(dictionary(part, true));
                part.clear();
            }
        }
        if (!part.empty())
            enqueue(dictionary(part, true));
        enqueue(dictionary({}, false));
        building_dictionary_ = false;
    }
    void deliver(Payload p, const data::SeriesRegistry::Dictionary& dict) {
        if (!subscribed_ || closing_)
            return;
        data::SeriesRegistry::Dictionary delta;
        for (const auto& e : dict)
            if (!known_.count(e->id)) {
                known_.insert(e->id);
                delta.push_back(e);
            }
        if (!delta.empty())
            enqueue(dictionary(delta, false));
        auto selected = filter(p, dict, subscription_, &watermarks_);
        if (!selected.owner)
            return;
        for (const auto& batch : split(selected, subscription_.max_points))
            enqueue({Data, uint32_t(get32(batch.data + 24) & 3), batch});
    }
    void apply_subscription(Subscription s) {
        subscription_ = std::move(s);
        watermarks_.clear();
        subscribed_ = true;
        // Replacing a subscription discards unsent data from the previous set.
        const auto removed = out_.discard_data() + pending_data_.discard_data();
        hub_.dropped_data_frames += removed;
        dropped_ += removed;
        if (subscription_.since_ns) {
            const auto dict = hub_.dictionary();
            for (const auto& p : hub_.history())
                deliver(p, dict);
        }
    }
    void read() {
        socket_.async_read(read_buffer_, [self = shared_from_this()](
                                             beast::error_code ec, size_t) {
            if (ec) {
                self->heartbeat_.cancel();
                self->cadence_.cancel();
                return;
            }
            self->received();
        });
    }
    void received() {
        auto bytes = beast::buffers_to_string(read_buffer_.data());
        read_buffer_.consume(read_buffer_.size());
        auto p = reinterpret_cast<const uint8_t*>(bytes.data());
        auto n = bytes.size();
        if (!socket_.got_binary() || n < 16 || get16(p) != 0x4c49 ||
            p[2] != 2 || get32(p + 8) != n - 16 || get32(p + 12) != 0) {
            close(1002);
            return;
        }
        if (p[3] == Pong && n == 24)
            last_pong_ = steady_ns();
        else if (p[3] == Ping && n == 24)
            enqueue(heartbeat_frame(Pong));
        else if (p[3] == Subscribe) {
            Subscription s;
            if (!parse_subscription(p + 16, n - 16, &s)) {
                close(1002);
                return;
            }
            if (dict_done_)
                apply_subscription(std::move(s));
            else
                pending_subscription_ = std::move(s);
        } else if (p[3] == Resync && n == 32)
            request_reset(3);
        else {
            close(1002);
            return;
        }
        read();
    }
    Frame heartbeat_frame(uint8_t type) {
        return ws::heartbeat(type, epoch_ns());
    }
    void heartbeat() {
        heartbeat_.expires_after(std::chrono::seconds(5));
        heartbeat_.async_wait(
            [self = shared_from_this()](beast::error_code ec) {
                if (ec || self->closing_)
                    return;
                if (heartbeat_expired(steady_ns(), self->last_pong_)) {
                    self->close(1008);
                    return;
                }
                self->enqueue(self->heartbeat_frame(Ping));
                self->heartbeat();
            });
    }
    void cadence() {
        cadence_.expires_after(std::chrono::milliseconds(1000));
        cadence_.async_wait([self = shared_from_this()](beast::error_code ec) {
            if (ec || self->closing_)
                return;
            const auto now = steady_ns();
            if (self->subscribed_ &&
                now - self->last_flush_ >=
                    uint64_t(self->subscription_.cadence_ms) * 1000000) {
                self->last_flush_ = now;
                const auto dict = self->hub_.dictionary();
                while (!self->pending_data_.empty()) {
                    auto frame = self->pending_data_.pop();
                    self->deliver(frame.payload, dict);
                }
            }
            self->cadence();
        });
    }
    // Note:.agents/notes/implemented/architecture/2026-11-26-adr-012-rest-control-ws-data.md
    void write() {
        if (current_)
            return;
        if (closing_) {
            heartbeat_.cancel();
            cadence_.cancel();
            if (socket_.is_open() && !std::exchange(close_started_, true))
                socket_.async_close(websocket::close_reason(close_code_),
                                    [self = shared_from_this()](auto) {});
            return;
        }
        if (reset_reason_) {
            auto reason = std::exchange(reset_reason_, 0);
            const auto removed =
                out_.discard_data() + pending_data_.discard_data();
            dropped_ += removed;
            hub_.dropped_data_frames += removed;
            // New seq values are assigned only at write time. The in-flight
            // frame has completed before RESYNC can enter this path.
            auto status = out_.push(resync(reason, seq_, dropped_));
            if (status < 0) {
                closing_ = true;
                close_code_ = 1008;
                write();
                return;
            }
            full_dictionary();
        }
        if (out_.empty())
            return;
        current_ = out_.pop();
        header_ = header(*current_, ++seq_);
        std::array<net::const_buffer, 2> buffers = {
            net::buffer(header_),
            net::buffer(current_->payload.data, current_->payload.size)};
        socket_.async_write(
            buffers, [self = shared_from_this()](beast::error_code ec, size_t) {
                bool terminal = self->current_->type == Dict &&
                                self->current_->flags == 0 &&
                                self->current_->payload.size == 4 &&
                                get32(self->current_->payload.data) == 0;
                self->current_.reset();
                if (ec) {
                    self->heartbeat_.cancel();
                    self->cadence_.cancel();
                    return;
                }
                if (terminal) {
                    self->dict_done_ = true;
                    if (self->pending_subscription_) {
                        auto s = std::move(*self->pending_subscription_);
                        self->pending_subscription_.reset();
                        self->apply_subscription(std::move(s));
                    }
                }
                self->write();
            });
    }
};
}  // namespace
void start_session(beast::tcp_stream stream,
                   beast::http::request<beast::http::string_body> request,
                   Hub& hub) {
    std::make_shared<Session>(std::move(stream), hub)
        ->accept(std::move(request));
}
}  // namespace illuminator::server::ws
