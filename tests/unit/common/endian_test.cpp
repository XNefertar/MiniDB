#include "minidb/common/endian.h"

#include <array>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(EndianTest, EncodesLittleEndianBytes) {
    std::array<std::uint8_t, 4> bytes{};
    EncodeLittleEndian(bytes.data(), std::uint32_t{0x12345678});
    EXPECT_EQ(bytes, (std::array<std::uint8_t, 4>{0x78, 0x56, 0x34, 0x12}));
    EXPECT_EQ(DecodeLittleEndian<std::uint32_t>(bytes.data()), 0x12345678u);
}

TEST(EndianTest, EncodesBigEndianBytes) {
    std::array<std::uint8_t, 4> bytes{};
    EncodeBigEndian(bytes.data(), std::uint32_t{0x12345678});
    EXPECT_EQ(bytes, (std::array<std::uint8_t, 4>{0x12, 0x34, 0x56, 0x78}));
    EXPECT_EQ(DecodeBigEndian<std::uint32_t>(bytes.data()), 0x12345678u);
}

template <typename T>
void CheckRoundTrip(std::uint8_t* bytes, T value) {
    EncodeLittleEndian(bytes, value);
    EXPECT_EQ(DecodeLittleEndian<T>(bytes), value);
    EncodeBigEndian(bytes, value);
    EXPECT_EQ(DecodeBigEndian<T>(bytes), value);
}

TEST(EndianTest, RoundTripsIntegralTypes) {
    std::array<std::uint8_t, sizeof(std::uint64_t)> bytes{};
    CheckRoundTrip(bytes.data(), std::int8_t{-1});
    CheckRoundTrip(bytes.data(), std::uint16_t{0xA1B2});
    CheckRoundTrip(bytes.data(), std::int32_t{-123456789});
    CheckRoundTrip(bytes.data(),
                   std::numeric_limits<std::uint64_t>::max());
    CheckRoundTrip(bytes.data(),
                   std::numeric_limits<std::int64_t>::min());
    CheckRoundTrip(bytes.data(), true);
}

} // namespace
} // namespace minidb::common
