// Common module: crash point implementation.

#include "minidb/common/crash_point.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <mutex>
#include <string>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace minidb::common {
namespace {

struct CrashPointState {
    std::atomic<bool> enabled{false};
    std::mutex mutex;
    std::string target_name;
};

CrashPointState& State() {
    static CrashPointState state;
    return state;
}

#if defined(__unix__) || defined(__APPLE__)
void WriteStderr(std::string_view text) noexcept {
    const char* data = text.data();
    std::size_t remaining = text.size();
    while (remaining > 0) {
        const auto written = ::write(STDERR_FILENO, data, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        data += written;
        remaining -= static_cast<std::size_t>(written);
    }
}

[[noreturn]] void Terminate() noexcept {
    // _exit skips atexit handlers, destructors and stdio flushing, which
    // approximates a kill -9 crash for recovery tests.
    ::_exit(9);
}
#else
[[noreturn]] void Terminate() noexcept {
    std::_Exit(9);
}
#endif

} // namespace

void CrashPoint::Hit(std::string_view name) noexcept {
    auto& state = State();
    if (!state.enabled.load(std::memory_order_acquire)) {
        return;
    }

    bool matched = false;
    {
        const std::lock_guard lock{state.mutex};
        matched = !state.target_name.empty() &&
                  name == std::string_view{state.target_name};
    }
    if (!matched) {
        return;
    }

#if defined(__unix__) || defined(__APPLE__)
    WriteStderr("MiniDB crash point hit: ");
    WriteStderr(name);
    WriteStderr("\n");
#endif
    Terminate();
}

void CrashPoint::SetEnabled(bool enabled) noexcept {
    State().enabled.store(enabled, std::memory_order_release);
}

void CrashPoint::SetTargetName(std::string_view name) noexcept {
    auto& state = State();
    const std::lock_guard lock{state.mutex};
    try {
        state.target_name.assign(name);
    } catch (...) {
        state.target_name.clear();
    }
}

void CrashPoint::ResetForTest() noexcept {
    auto& state = State();
    state.enabled.store(false, std::memory_order_release);
    const std::lock_guard lock{state.mutex};
    state.target_name.clear();
}

} // namespace minidb::common
