#include "src/cli/supervisor.h"
#include <csignal>
#include <initializer_list>
#include <execinfo.h>
#include <unistd.h>
namespace illuminator::cli {
namespace {
volatile sig_atomic_t stopped = 0;
void stop(int) {
    stopped = 1;
}
void crash(int signal) {
    void* frames[64];
    const int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    _exit(70);
}
}  // namespace
void install_handlers() {
    struct sigaction action {};
    sigemptyset(&action.sa_mask);
    action.sa_handler = stop;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    action.sa_handler = crash;
    action.sa_flags = SA_RESETHAND;
    for (int s : {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE})
        sigaction(s, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
}
bool interrupted() {
    return stopped != 0;
}
}  // namespace illuminator::cli
