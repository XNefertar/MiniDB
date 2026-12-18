#pragma once

#include <functional>
#include <initializer_list>
#include <string_view>

namespace minidb::common {

enum class LogLevel {
    kTrace = 0,
    kDebug,
    kInfo,
    kWarn,
    kError,
    kFatal,
};

struct LogField {
    std::string_view key;
    std::string_view value;
};

class Logger {
public:
    using Sink = std::function<void(std::string_view)>;

    static Logger& Instance();

    void SetLevel(LogLevel level) noexcept;
    LogLevel GetLevel() const noexcept;

    // Empty sink restores the default output (stderr).
    void SetSink(Sink sink);

    // Thread-safe. Lines below the configured level are dropped.
    void Log(LogLevel level,
             std::string_view module,
             std::string_view message,
             std::initializer_list<LogField> fields = {});
};

} // namespace minidb::common

// Keep the original global names available as aliases.
using minidb::common::LogField;
using minidb::common::LogLevel;
using minidb::common::Logger;

#define MINIDB_LOG(level, module, message, ...)                              \
    ::minidb::common::Logger::Instance().Log(                                \
        (level), (module), (message) __VA_OPT__(, __VA_ARGS__))

#define LOG_TRACE(module, message, ...)                                      \
    MINIDB_LOG(::minidb::common::LogLevel::kTrace, module, message           \
                   __VA_OPT__(, __VA_ARGS__))
#define LOG_DEBUG(module, message, ...)                                      \
    MINIDB_LOG(::minidb::common::LogLevel::kDebug, module, message           \
                   __VA_OPT__(, __VA_ARGS__))
#define LOG_INFO(module, message, ...)                                       \
    MINIDB_LOG(::minidb::common::LogLevel::kInfo, module, message            \
                   __VA_OPT__(, __VA_ARGS__))
#define LOG_WARN(module, message, ...)                                       \
    MINIDB_LOG(::minidb::common::LogLevel::kWarn, module, message            \
                   __VA_OPT__(, __VA_ARGS__))
#define LOG_ERROR(module, message, ...)                                      \
    MINIDB_LOG(::minidb::common::LogLevel::kError, module, message           \
                   __VA_OPT__(, __VA_ARGS__))
#define LOG_FATAL(module, message, ...)                                      \
    MINIDB_LOG(::minidb::common::LogLevel::kFatal, module, message           \
                   __VA_OPT__(, __VA_ARGS__))
