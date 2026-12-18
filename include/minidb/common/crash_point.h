#pragma once

#include <string_view>
namespace minidb::common {
class CrashPoint {
public:
    static void Hit(std::string_view name) noexcept;
    static void SetEnabled(bool enabled) noexcept;
    static void SetTargetName(std::string_view name) noexcept;
    static void ResetForTest() noexcept;
};

} // namespace minidb::common

#define MINIDB_CRASH_POINT(name) ::minidb::common::CrashPoint::Hit(name)
