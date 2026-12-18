// Common module: ConfigManager implementation.

#include "minidb/common/config.h"

#include <charconv>
#include <initializer_list>
#include <limits>
#include <optional>
#include <system_error>
#include <utility>

namespace minidb::common {
namespace {

constexpr std::string_view kWhitespace = " \t\n\r\f\v";

std::string_view Trim(std::string_view text) noexcept {
    const auto begin = text.find_first_not_of(kWhitespace);
    if (begin == std::string_view::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(kWhitespace);
    return text.substr(begin, end - begin + 1);
}

std::string ToLowerAscii(std::string_view text) {
    std::string lowered;
    lowered.reserve(text.size());
    for (char ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            lowered.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            lowered.push_back(ch);
        }
    }
    return lowered;
}

Status ParseError(std::string_view key, std::string_view value,
                  std::string_view expected) {
    std::string message{"invalid value for config key '"};
    message += key;
    message += "': '";
    message += value;
    message += "' (expected ";
    message += expected;
    message += ')';
    return Status::InvalidArgument(std::move(message));
}

Status NotFoundError(std::string_view key) {
    std::string message{"config key not found: "};
    message += key;
    return Status::NotFound(std::move(message));
}

Result<std::uint64_t> ParseU64(std::string_view key, std::string_view raw) {
    const auto text = Trim(raw);
    if (text.empty()) {
        return ParseError(key, raw, "unsigned integer");
    }
    std::uint64_t value = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, 10);
    if (ec != std::errc{} || ptr != end) {
        return ParseError(key, raw, "unsigned integer");
    }
    return value;
}

Result<std::int64_t> ParseI64(std::string_view key, std::string_view raw) {
    auto text = Trim(raw);
    if (text.empty()) {
        return ParseError(key, raw, "signed integer");
    }
    if (text.front() == '+') {
        text.remove_prefix(1);
        if (text.empty() || text.front() == '-' || text.front() == '+') {
            return ParseError(key, raw, "signed integer");
        }
    }
    std::int64_t value = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, 10);
    if (ec != std::errc{} || ptr != end) {
        return ParseError(key, raw, "signed integer");
    }
    return value;
}

struct SuffixMultiplier {
    std::string_view suffix;
    std::uint64_t multiplier;
};

Result<std::uint64_t> ParseScaledU64(
    std::string_view key, std::string_view raw,
    const std::initializer_list<SuffixMultiplier> suffixes,
    std::string_view expected) {
    const auto text = Trim(raw);
    if (text.empty()) {
        return ParseError(key, raw, expected);
    }

    std::size_t digits_end = 0;
    while (digits_end < text.size() && text[digits_end] >= '0' &&
           text[digits_end] <= '9') {
        ++digits_end;
    }
    if (digits_end == 0) {
        return ParseError(key, raw, expected);
    }

    std::uint64_t number = 0;
    const auto* digits_begin = text.data();
    const auto* digits_end_ptr = digits_begin + digits_end;
    const auto [ptr, ec] =
        std::from_chars(digits_begin, digits_end_ptr, number, 10);
    if (ec != std::errc{} || ptr != digits_end_ptr) {
        return ParseError(key, raw, expected);
    }

    const auto suffix = Trim(text.substr(digits_end));
    if (suffix.empty()) {
        return number;
    }

    const auto lowered_suffix = ToLowerAscii(suffix);
    for (const auto& entry : suffixes) {
        if (lowered_suffix == entry.suffix) {
            if (number > std::numeric_limits<std::uint64_t>::max() /
                             entry.multiplier) {
                return ParseError(key, raw, expected);
            }
            return number * entry.multiplier;
        }
    }
    return ParseError(key, raw, expected);
}

std::optional<std::string_view> FindRaw(
    const std::map<std::string, std::string, std::less<>>& values,
    std::string_view key) {
    const auto it = values.find(key);
    if (it == values.end()) {
        return std::nullopt;
    }
    return std::string_view{it->second};
}

} // namespace

Result<ConfigManager> ConfigManager::FromDefaults() {
    ConfigManager config;
    const auto set = [&config](std::string_view key,
                               std::string_view value) -> Status {
        return config.Set(key, value);
    };
    Status status = set("storage.page_size_bytes", "16384");
    if (!status.ok()) {
        return status;
    }
    status = set("storage.buffer_pool_frames", "1024");
    if (!status.ok()) {
        return status;
    }
    status = set("cluster.num_partitions", "256");
    if (!status.ok()) {
        return status;
    }
    status = set("cluster.replication_factor", "3");
    if (!status.ok()) {
        return status;
    }
    status = set("network.rpc_port", "7000");
    if (!status.ok()) {
        return status;
    }
    status = set("log.level", "info");
    if (!status.ok()) {
        return status;
    }
    return config;
}

Result<std::uint64_t> ConfigManager::GetU64(std::string_view key) const {
    const auto raw = FindRaw(_values, key);
    if (!raw.has_value()) {
        return NotFoundError(key);
    }
    return ParseU64(key, *raw);
}

Result<std::int64_t> ConfigManager::GetI64(std::string_view key) const {
    const auto raw = FindRaw(_values, key);
    if (!raw.has_value()) {
        return NotFoundError(key);
    }
    return ParseI64(key, *raw);
}

Result<bool> ConfigManager::GetBool(std::string_view key) const {
    const auto raw = FindRaw(_values, key);
    if (!raw.has_value()) {
        return NotFoundError(key);
    }
    const auto text = ToLowerAscii(Trim(*raw));
    if (text == "true" || text == "1") {
        return true;
    }
    if (text == "false" || text == "0") {
        return false;
    }
    return ParseError(key, *raw, "boolean (true/false/1/0)");
}

Result<std::string> ConfigManager::GetString(std::string_view key) const {
    const auto raw = FindRaw(_values, key);
    if (!raw.has_value()) {
        return NotFoundError(key);
    }
    return std::string{*raw};
}

Result<std::uint64_t> ConfigManager::GetBytes(std::string_view key) const {
    const auto raw = FindRaw(_values, key);
    if (!raw.has_value()) {
        return NotFoundError(key);
    }
    static constexpr std::initializer_list<SuffixMultiplier> kSizeSuffixes = {
        {"b", 1ULL},
        {"k", 1024ULL},
        {"kb", 1024ULL},
        {"kib", 1024ULL},
        {"m", 1024ULL * 1024ULL},
        {"mb", 1024ULL * 1024ULL},
        {"mib", 1024ULL * 1024ULL},
        {"g", 1024ULL * 1024ULL * 1024ULL},
        {"gb", 1024ULL * 1024ULL * 1024ULL},
        {"gib", 1024ULL * 1024ULL * 1024ULL},
        {"t", 1024ULL * 1024ULL * 1024ULL * 1024ULL},
        {"tb", 1024ULL * 1024ULL * 1024ULL * 1024ULL},
        {"tib", 1024ULL * 1024ULL * 1024ULL * 1024ULL},
    };
    return ParseScaledU64(key, *raw, kSizeSuffixes,
                          "byte size (e.g. 16384, 16KiB, 1MiB)");
}

Result<std::uint64_t> ConfigManager::GetMicros(std::string_view key) const {
    const auto raw = FindRaw(_values, key);
    if (!raw.has_value()) {
        return NotFoundError(key);
    }
    static constexpr std::initializer_list<SuffixMultiplier> kDurationSuffixes = {
        {"us", 1ULL},
        {"ms", 1'000ULL},
        {"s", 1'000'000ULL},
        {"sec", 1'000'000ULL},
        {"m", 60'000'000ULL},
        {"min", 60'000'000ULL},
        {"h", 3'600'000'000ULL},
        {"hr", 3'600'000'000ULL},
    };
    return ParseScaledU64(key, *raw, kDurationSuffixes,
                          "duration (e.g. 500us, 10ms, 5s)");
}

Status ConfigManager::Set(std::string_view key, std::string_view value) {
    if (key.empty()) {
        return Status::InvalidArgument("config key must not be empty");
    }
    if (key.find_first_of(kWhitespace) != std::string_view::npos) {
        return Status::InvalidArgument("config key must not contain whitespace");
    }
    _values.insert_or_assign(std::string{key}, std::string{value});
    return Status::Ok();
}

const std::map<std::string, std::string, std::less<>>& ConfigManager::Raw()
    const {
    return _values;
}

} // namespace minidb::common
