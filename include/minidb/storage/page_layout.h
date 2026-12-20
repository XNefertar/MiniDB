#pragma once

#include <cstddef>
#include <cstdint>

namespace minidb::storage::layout {

inline constexpr std::size_t kPageSize = 16 * 1024;
inline constexpr std::size_t kPageHeaderSize = 32;
inline constexpr std::size_t kSlotDirectoryOffset = kPageHeaderSize;
inline constexpr std::size_t kSlotSize = 8;
inline constexpr std::size_t kMaxRecordLength = 8192;
inline constexpr std::size_t kMaxSlotCount =
    (kPageSize - kPageHeaderSize) / kSlotSize;

inline constexpr std::uint16_t kSlotFlagDeleted = 1u << 0;

struct Slot {
    std::uint16_t offset{0};
    std::uint16_t length{0};
    std::uint16_t flags{0};
    std::uint16_t reserved{0};
};

static_assert(sizeof(Slot) == kSlotSize);
static_assert(offsetof(Slot, offset) == 0);
static_assert(offsetof(Slot, length) == 2);
static_assert(offsetof(Slot, flags) == 4);
static_assert(offsetof(Slot, reserved) == 6);

}  // namespace minidb::storage::layout