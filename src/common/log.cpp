// Common module: logging implementation.

#include "minidb/common/log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace minidb::common {
namespace {

constexpr std::string_view kLevelNames[] = {
    "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL",
};

std::string_view LevelName(LogLevel level) noexcept {
    const auto index = static_cast<std::size_t>(level);
    if (index >= std::size(kLevelNames)) {
        return "UNKNOWN";
    }
    return kLevelNames[index];
}

std::string FormatTimestamp(std::chrono::system_clock::time_point now) {
    using namespace std::chrono;

    const auto secs = time_point_cast<seconds>(now);
    const auto micros = duration_cast<microseconds>(now - secs).count();

    const std::time_t time = system_clock::to_time_t(secs);
    std::tm utc{};
    gmtime_r(&time, &utc);

    char date_buf[32];
    const auto date_len = std::strftime(
        date_buf, sizeof(date_buf), "%Y-%m-%dT%H:%M:%S", &utc);

    char out[64];
    const int written = std::snprintf(
        out, sizeof(out), "%.*s.%06lldZ", static_cast<int>(date_len), date_buf,
        static_cast<long long>(micros));
    if (written <= 0) {
        return "1970-01-01T00:00:00.000000Z";
    }
    return std::string{out, static_cast<std::size_t>(
                               written < static_cast<int>(sizeof(out))
                                   ? written
                                   : static_cast<int>(sizeof(out)) - 1)};
}

std::string CurrentThreadId() {
#if defined(__linux__)
    const long tid = static_cast<long>(::syscall(SYS_gettid));
    return std::to_string(tid);
#else
    return std::to_string(std::hash<std::thread::id>{}(
        std::this_thread::get_id()));
#endif
}

bool NeedsQuoting(std::string_view value) noexcept {
    if (value.empty()) {
        return true;
    }
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20 || byte == 0x7F || ch == '"' || ch == '\\' ||
            ch == '=') {
            return true;
        }
    }
    return false;
}

void AppendEscaped(std::string& out, std::string_view value) {
    if (!NeedsQuoting(value)) {
        out.append(value);
        return;
    }
    out.push_back('"');
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (byte < 0x20 || byte == 0x7F) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\x%02x",
                                  static_cast<unsigned int>(byte));
                    out += buf;
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
}

void AppendMessage(std::string& out, std::string_view message) {
    for (const char ch : message) {
        switch (ch) {
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
}

struct LoggerState {
    std::atomic<LogLevel> level{LogLevel::kInfo};
    std::mutex mutex;
    Logger::Sink sink;
};

LoggerState& State() {
    static LoggerState state;
    return state;
}

std::string FormatLine(LogLevel level, std::string_view module,
                       std::string_view message,
                       std::initializer_list<LogField> fields) {
    std::string line;
    line.reserve(96 + module.size() + message.size() + fields.size() * 32);

    line += FormatTimestamp(std::chrono::system_clock::now());
    line += " [";
    line += LevelName(level);
    line += "] [";
    line.append(module);
    line += "] [tid=";
    line += CurrentThreadId();
    line += "] ";
    AppendMessage(line, message);

    for (const auto& field : fields) {
        line.push_back(' ');
        line.append(field.key);
        line.push_back('=');
        AppendEscaped(line, field.value);
    }
    line.push_back('\n');
    return line;
}

} // namespace

Logger& Logger::Instance() {
    static Logger instance;
    return instance;
}

void Logger::SetLevel(LogLevel level) noexcept {
    State().level.store(level, std::memory_order_relaxed);
}

LogLevel Logger::GetLevel() const noexcept {
    return State().level.load(std::memory_order_relaxed);
}

void Logger::SetSink(Sink sink) {
    auto& state = State();
    const std::lock_guard lock{state.mutex};
    state.sink = std::move(sink);
}

void Logger::Log(LogLevel level, std::string_view module,
                 std::string_view message,
                 std::initializer_list<LogField> fields) {
    auto& state = State();
    if (static_cast<int>(level) <
        static_cast<int>(state.level.load(std::memory_order_relaxed))) {
        return;
    }

    const std::string line = FormatLine(level, module, message, fields);

    const std::lock_guard lock{state.mutex};
    if (state.sink) {
        state.sink(line);
    } else {
        std::fwrite(line.data(), 1, line.size(), stderr);
        std::fflush(stderr);
    }
}

} // namespace minidb::common
