#pragma once

#include <cstdint>

namespace minidb::common {
class Clock {
public:
    virtual ~Clock() = default;
    virtual std::uint64_t NowMicros() const = 0;
    virtual std::int64_t SteadyMicros() const = 0;
};

class SystemClock final : public Clock {
public:
    std::uint64_t NowMicros() const override;
    std::int64_t SteadyMicros() const override;
};

class FakeClock final : public Clock {
public:
    std::uint64_t NowMicros() const override;
    std::int64_t SteadyMicros() const override;

    void SetNowMicros(std::uint64_t value);
    void SetSteadyMicros(std::int64_t value);
    void AdvanceMicros(std::int64_t delta);

private:
    std::uint64_t _now_micros{0};
    std::int64_t _steady_micros{0};
};

} // namespace minidb::common