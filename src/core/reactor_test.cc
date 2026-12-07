#include "src/core/platform/posix/posix_reactor.h"
#include "src/testkit/scripted_reactor.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

namespace illuminator::core::platform::posix {

namespace {
struct PipeEvents {
    PipeEvents(PosixReactor* value, int descriptor)
        : reactor(value), fd(descriptor) {}

    PosixReactor* reactor = nullptr;
    int fd = -1;
    std::atomic<uint32_t> readable_count{0};
    std::atomic<uint32_t> error_count{0};
    std::mutex mutex;
    std::condition_variable cv;
};

struct ReactorRunner {
    explicit ReactorRunner(PosixReactor& value)
        : reactor(value), thread([&value] { (void)value.Run(); }) {}
    ~ReactorRunner() {
        reactor.Stop();
        if (thread.joinable())
            thread.join();
    }
    PosixReactor& reactor;
    std::thread thread;
};

void OnReadable(void* context, uint32_t events) {
    auto* state = static_cast<PipeEvents*>(context);
    std::array<char, 32> buffer{};
    while (read(state->fd, buffer.data(), buffer.size()) > 0) {
    }
    if ((events & ::illuminator::core::kReadable) != 0) {
        state->readable_count.fetch_add(1, std::memory_order_release);
        state->cv.notify_all();
    }
}

void OnError(void* context, ::illuminator::core::StatusCode error) {
    auto* state = static_cast<PipeEvents*>(context);
    if (error == ::illuminator::core::StatusCode::kIo) {
        state->error_count.fetch_add(1, std::memory_order_release);
    }
    state->cv.notify_all();
}

template <typename Predicate>
bool WaitFor(std::condition_variable& cv, std::mutex& mutex,
             Predicate predicate) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, std::chrono::seconds(2), predicate);
}

void OnPost(void* context, uint32_t events) {
    (void)events;
    auto* state = static_cast<PipeEvents*>(context);
    state->readable_count.fetch_add(1, std::memory_order_release);
    state->cv.notify_all();
}

struct RearmRequest {
    RearmRequest(PosixReactor* value, int descriptor)
        : reactor(value), fd(descriptor) {}

    PosixReactor* reactor;
    int fd;
    std::atomic<bool> completed{false};
    std::atomic<bool> succeeded{false};
    std::mutex mutex;
    std::condition_variable cv;
};

void RearmOnReactor(void* context, uint32_t events) {
    (void)events;
    auto* request = static_cast<RearmRequest*>(context);
    const auto status =
        request->reactor->Rearm(request->fd, ::illuminator::core::kReadable);
    request->succeeded.store(status.ok(), std::memory_order_release);
    request->completed.store(true, std::memory_order_release);
    request->cv.notify_all();
}

struct ScriptedEvents {
    uint32_t callbacks = 0;
    uint32_t errors = 0;
    uint32_t posts = 0;
};

void OnScriptedEvent(void* context, uint32_t events) {
    (void)events;
    ++static_cast<ScriptedEvents*>(context)->callbacks;
}

void OnScriptedError(void* context, ::illuminator::core::StatusCode error) {
    if (error == ::illuminator::core::StatusCode::kIo) {
        ++static_cast<ScriptedEvents*>(context)->errors;
    }
}

void OnScriptedPost(void* context, uint32_t events) {
    (void)events;
    ++static_cast<ScriptedEvents*>(context)->posts;
}
}  // namespace

TEST(PosixReactorTest, OneShotRearmAndErrorDispatch) {
    PosixReactor reactor;
    ASSERT_TRUE(reactor.Init().ok());

    int first_pipe[2];
    ASSERT_EQ(pipe2(first_pipe, O_NONBLOCK | O_CLOEXEC), 0);
    PipeEvents readable{&reactor, first_pipe[0]};
    ASSERT_TRUE(reactor
                    .Watch(first_pipe[0], ::illuminator::core::kReadable,
                           &OnReadable, &OnError, &readable)
                    .ok());
    int error_pipe[2];
    ASSERT_EQ(pipe2(error_pipe, O_NONBLOCK | O_CLOEXEC), 0);
    PipeEvents error{&reactor, error_pipe[0]};
    ASSERT_TRUE(reactor
                    .Watch(error_pipe[0], ::illuminator::core::kReadable,
                           &OnReadable, &OnError, &error)
                    .ok());
    ReactorRunner runner(reactor);

    const char byte = 'x';
    ASSERT_EQ(write(first_pipe[1], &byte, sizeof(byte)), 1);
    ASSERT_TRUE(WaitFor(readable.cv, readable.mutex, [&] {
        return readable.readable_count.load(std::memory_order_acquire) == 1;
    }));
    ASSERT_EQ(write(first_pipe[1], &byte, sizeof(byte)), 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_EQ(readable.readable_count.load(std::memory_order_acquire), 1u);

    RearmRequest request{&reactor, first_pipe[0]};
    ::illuminator::core::PostTask rearm_task(&RearmOnReactor, &request);
    ASSERT_TRUE(reactor.Post(&rearm_task).ok());
    ASSERT_TRUE(WaitFor(request.cv, request.mutex, [&] {
        return request.completed.load(std::memory_order_acquire);
    }));
    ASSERT_TRUE(request.succeeded.load(std::memory_order_acquire));
    ASSERT_EQ(write(first_pipe[1], &byte, sizeof(byte)), 1);
    ASSERT_TRUE(WaitFor(readable.cv, readable.mutex, [&] {
        return readable.readable_count.load(std::memory_order_acquire) == 2;
    }));

    ::illuminator::core::PostTask post(&OnPost, &readable);
    ASSERT_TRUE(reactor.Post(&post).ok());
    ASSERT_TRUE(WaitFor(readable.cv, readable.mutex, [&] {
        return readable.readable_count.load(std::memory_order_acquire) == 3;
    }));

    ::illuminator::core::PostTask post_a(&OnPost, &readable);
    ::illuminator::core::PostTask post_b(&OnPost, &readable);
    ::illuminator::core::PostTask post_c(&OnPost, &readable);
    ::illuminator::core::PostTask post_d(&OnPost, &readable);
    std::atomic<bool> posts_succeeded{true};
    std::thread first_producer([&] {
        if (!reactor.Post(&post_a).ok() || !reactor.Post(&post_b).ok()) {
            posts_succeeded.store(false, std::memory_order_release);
        }
    });
    std::thread second_producer([&] {
        if (!reactor.Post(&post_c).ok() || !reactor.Post(&post_d).ok()) {
            posts_succeeded.store(false, std::memory_order_release);
        }
    });
    first_producer.join();
    second_producer.join();
    ASSERT_TRUE(posts_succeeded.load(std::memory_order_acquire));
    ASSERT_TRUE(WaitFor(readable.cv, readable.mutex, [&] {
        return readable.readable_count.load(std::memory_order_acquire) == 7;
    }));

    close(error_pipe[1]);
    ASSERT_TRUE(WaitFor(error.cv, error.mutex, [&] {
        return error.error_count.load(std::memory_order_acquire) == 1;
    }));

    reactor.Stop();
    if (runner.thread.joinable())
        runner.thread.join();
    const auto unwatch_status = reactor.Unwatch(first_pipe[0]);
    (void)unwatch_status;
    close(first_pipe[0]);
    close(first_pipe[1]);
    close(error_pipe[0]);
}

TEST(ScriptedReactorTest, OneShotRearmErrorAndPostSemantics) {
    illuminator::testkit::ManualClock clock(500);
    illuminator::testkit::ScriptedReactor reactor(clock);
    ScriptedEvents events;

    ASSERT_TRUE(reactor
                    .Watch(5, ::illuminator::core::kReadable, &OnScriptedEvent,
                           &OnScriptedError, &events)
                    .ok());
    ASSERT_TRUE(reactor.Fire(5, ::illuminator::core::kReadable).ok());
    EXPECT_EQ(events.callbacks, 1u);
    EXPECT_FALSE(reactor.Fire(5, ::illuminator::core::kReadable).ok());
    ASSERT_TRUE(reactor.Rearm(5, ::illuminator::core::kReadable).ok());
    ASSERT_TRUE(reactor.Fire(5, ::illuminator::core::kReadable).ok());
    EXPECT_EQ(events.callbacks, 2u);

    ASSERT_TRUE(reactor
                    .Watch(6, ::illuminator::core::kReadable, &OnScriptedEvent,
                           &OnScriptedError, &events)
                    .ok());
    ASSERT_TRUE(reactor.Fire(6, ::illuminator::core::kHangup).ok());
    EXPECT_EQ(events.errors, 1u);

    ::illuminator::core::PostTask post(&OnScriptedPost, &events);
    ASSERT_TRUE(reactor.Post(&post).ok());
    reactor.DrainPosted();
    EXPECT_EQ(events.posts, 1u);
    EXPECT_EQ(reactor.NowNs(), 500u);
}

}  // namespace illuminator::core::platform::posix
