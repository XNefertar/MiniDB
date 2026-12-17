#pragma once

#include <span>
#include <cstdint>

namespace minidb::common {
class Crc32c {
public:
    Crc32c() noexcept;

    void Update(std::span<const std::uint8_t> data) noexcept;
    std::uint32_t Value() const noexcept;

private:
    std::uint32_t _state;
};

std::uint32_t Crc32cOf(std::span<const std::uint8_t> data) noexcept;

} // namespace minidb::common