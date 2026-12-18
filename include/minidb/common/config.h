#pragma once

#include "minidb/common/result.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace minidb::common {

// Thread-ownership: ConfigManager is not thread-safe; callers provide
// synchronization or use it as an immutable snapshot after startup.
class ConfigManager {
public:
    static Result<ConfigManager> FromDefaults();

    Result<std::uint64_t> GetU64(std::string_view key) const;
    Result<std::int64_t> GetI64(std::string_view key) const;
    Result<bool> GetBool(std::string_view key) const;
    Result<std::string> GetString(std::string_view key) const;

    // Parses byte sizes: plain bytes, or suffixes B/K/KB/KiB/M/MB/MiB/G/GB/GiB/T/TB/TiB
    // (all suffixes are binary, i.e. 1 KiB = 1024 bytes).
    Result<std::uint64_t> GetBytes(std::string_view key) const;

    // Parses durations: plain microseconds, or suffixes us/ms/s/m/min/h.
    Result<std::uint64_t> GetMicros(std::string_view key) const;

    Status Set(std::string_view key, std::string_view value);
    const std::map<std::string, std::string, std::less<>>& Raw() const;

private:
    std::map<std::string, std::string, std::less<>> _values;
};

} // namespace minidb::common
