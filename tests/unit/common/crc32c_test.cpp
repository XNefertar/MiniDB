#include "minidb/common/crc32c.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

std::span<const std::uint8_t> AsBytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

TEST(Crc32cTest, MatchesStandardCheckValue) {
    EXPECT_EQ(Crc32cOf(AsBytes("123456789")), 0xE3069283u);
}

TEST(Crc32cTest, MatchesRfc3720Vectors) {
    std::array<std::uint8_t, 32> zeros{};
    std::array<std::uint8_t, 32> ones{};
    ones.fill(0xFF);
    std::array<std::uint8_t, 32> ascending{};
    for (std::size_t i = 0; i < ascending.size(); ++i) {
        ascending[i] = static_cast<std::uint8_t>(i);
    }
    std::array<std::uint8_t, 32> descending{};
    for (std::size_t i = 0; i < descending.size(); ++i) {
        descending[i] = static_cast<std::uint8_t>(31 - i);
    }

    EXPECT_EQ(Crc32cOf(zeros), 0x8A9136AAu);
    EXPECT_EQ(Crc32cOf(ones), 0x62A8AB43u);
    EXPECT_EQ(Crc32cOf(ascending), 0x46DD794Eu);
    EXPECT_EQ(Crc32cOf(descending), 0x113FDB5Cu);
}

TEST(Crc32cTest, EmptyInputHasZeroChecksum) {
    EXPECT_EQ(Crc32cOf(std::span<const std::uint8_t>{}), 0u);
}

TEST(Crc32cTest, IncrementalUpdateMatchesOneShot) {
    const std::string_view text = "The quick brown fox jumps over the lazy dog";
    const auto bytes = AsBytes(text);

    Crc32c incremental;
    incremental.Update(bytes.first(10));
    EXPECT_EQ(incremental.Value(), Crc32cOf(bytes.first(10)));
    incremental.Update(bytes.subspan(10, 15));
    incremental.Update(bytes.subspan(25));
    EXPECT_EQ(incremental.Value(), Crc32cOf(bytes));
}

} // namespace
} // namespace minidb::common
