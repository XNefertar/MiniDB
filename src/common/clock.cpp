#include "minidb/common/clock.h"

#include <chrono>
#include <limits>

namespace minidb::common {
namespace {

std::int64_t SaturatingAdd(std::int64_t value, std::int64_t delta) noexcept {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    if (delta > 0 && value > kMax - delta) {
        return kMax;
    }
    if (delta < 0 && value < kMin - delta) {
        return kMin;
    }
    return value + delta;
}

std::uint64_t SaturatingAdd(std::uint64_t value, std::uint64_t delta) noexcept {
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    return value > kMax - delta ? kMax : value + delta;
}

} // namespace

std::uint64_t SystemClock::NowMicros() const {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto us = duration_cast<microseconds>(now.time_since_epoch()).count();
    return static_cast<std::uint64_t>(us);
}

std::int64_t SystemClock::SteadyMicros() const {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    const auto us = duration_cast<microseconds>(now.time_since_epoch()).count();
    return static_cast<std::int64_t>(us);
}

std::uint64_t FakeClock::NowMicros() const {
    return _now_micros;
}

std::int64_t FakeClock::SteadyMicros() const {
    return _steady_micros;
}

void FakeClock::SetNowMicros(std::uint64_t value) {
    _now_micros = value;
}

void FakeClock::SetSteadyMicros(std::int64_t value) {
    _steady_micros = value;
}

void FakeClock::AdvanceMicros(std::int64_t delta) {
    if (delta >= 0) {
        _now_micros = SaturatingAdd(_now_micros, static_cast<std::uint64_t>(delta));
    } else {
        const auto decrement =
            static_cast<std::uint64_t>(-(delta + 1)) + 1u;
        _now_micros =
            _now_micros > decrement ? _now_micros - decrement : 0;
    }
    _steady_micros = SaturatingAdd(_steady_micros, delta);
}

} // namespace minidb::common