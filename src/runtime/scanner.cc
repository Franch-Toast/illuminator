#include "src/runtime/scanner.h"
#include "src/core/logging.h"
#include <filesystem>
#include <set>
#include <fnmatch.h>
#include <sys/inotify.h>
#include <unistd.h>
namespace illuminator::runtime {
Scanner::Scanner(std::vector<std::string> d, std::string g)
    : dirs_(std::move(d)), glob_(std::move(g)) {
    fd_ = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd_ < 0) {
        IL_LOG_WARN("inotify unavailable; startup scan remains active");
        return;
    }
    for (const auto& dir : dirs_)
        if (inotify_add_watch(
                fd_, dir.c_str(),
                IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE) < 0)
            IL_LOG_WARN("inotify watch unavailable: {}", dir);
}
Scanner::~Scanner() {
    if (fd_ >= 0)
        ::close(fd_);
}
std::vector<std::string> Scanner::scan() const {
    std::set<std::string> paths;
    for (const auto& dir : dirs_) {
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, ec);
        size_t count = 0;
        if (ec)
            continue;
        for (const auto& entry : it) {
            if (++count > 1000) {
                IL_LOG_WARN("plugin directory truncated at 1000 entries: {}",
                            dir);
                break;
            }
            if (fnmatch(glob_.c_str(), entry.path().filename().c_str(), 0) != 0)
                continue;
            auto path = std::filesystem::canonical(entry.path(), ec);
            if (!ec && std::filesystem::is_regular_file(path, ec))
                paths.insert(path.string());
        }
    }
    return {paths.begin(), paths.end()};
}
bool Scanner::poll(uint64_t now) {
    if (fd_ >= 0) {
        alignas(inotify_event) char buf[8192];
        bool seen = false;
        while (::read(fd_, buf, sizeof(buf)) > 0)
            seen = true;
        if (seen)
            changed_ = now;
    }
    if (changed_ && now >= *changed_ && now - *changed_ >= 500000000ULL) {
        changed_.reset();
        ++rescans_;
        return true;
    }
    return false;
}
}  // namespace illuminator::runtime
