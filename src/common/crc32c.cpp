// Common module: CRC32C implementation.

#include "minidb/common/crc32c.h"

#include <array>

namespace minidb::common {
namespace {

// CRC-32C (Castagnoli) reflected polynomial: 0x1EDC6F41 reversed.
constexpr std::uint32_t kReflectedPolynomial = 0x82F63B78u;
constexpr std::uint32_t kInitialState = 0xFFFFFFFFu;
constexpr std::uint32_t kFinalXor = 0xFFFFFFFFu;

constexpr std::array<std::uint32_t, 256> MakeTable() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0 ? (crc >> 1) ^ kReflectedPolynomial
                                  : (crc >> 1);
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr std::array<std::uint32_t, 256> kTable = MakeTable();

constexpr std::uint32_t UpdateByte(std::uint32_t state,
                                   std::uint8_t byte) noexcept {
    return (state >> 8) ^ kTable[(state ^ byte) & 0xFFu];
}

} // namespace

Crc32c::Crc32c() noexcept : _state(kInitialState) {}

void Crc32c::Update(std::span<const std::uint8_t> data) noexcept {
    for (std::uint8_t byte : data) {
        _state = UpdateByte(_state, byte);
    }
}

std::uint32_t Crc32c::Value() const noexcept {
    return _state ^ kFinalXor;
}

std::uint32_t Crc32cOf(std::span<const std::uint8_t> data) noexcept {
    Crc32c crc;
    crc.Update(data);
    return crc.Value();
}

} // namespace minidb::common
