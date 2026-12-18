#pragma once

#include <compare>
#include <cstdint>
#include <functional>
#include <limits>

namespace minidb::common {
using PageIdValue = std::uint64_t;
using LSN = std::uint64_t;
using FrameId = std::uint32_t;
using ShardId = std::uint32_t;
using NodeId = std::uint32_t;
using PartitionId = std::uint32_t;
using RaftTerm = std::uint64_t;
using RaftIndex = std::uint64_t;
using CommitTs = std::uint64_t;
using ReadTs = std::uint64_t;
using TxnId = std::uint64_t;
using TableId = std::uint64_t;
using IndexId = std::uint64_t;

inline constexpr FrameId kInvalidFrameId = std::numeric_limits<FrameId>::max();

struct PageId {
    PageIdValue value{0};

    constexpr std::uint32_t file_id() const noexcept {
        return static_cast<std::uint32_t>(value >> 32);
    }

    constexpr std::uint32_t page_no() const noexcept {
        return static_cast<std::uint32_t>(value & 0xFFFFFFFFu);
    }

    constexpr bool valid() const noexcept {
        return value != 0;
    }

    static constexpr PageId Make(std::uint32_t file,
                                std::uint32_t page) noexcept {
        return PageId{(static_cast<std::uint64_t>(file) << 32) | page};
    }

    constexpr bool operator==(const PageId&) const noexcept = default;
    constexpr auto operator<=>(const PageId&) const noexcept = default;
};

struct RID {
    PageId page_id;
    std::uint32_t slot_id{0};
    constexpr bool operator==(const RID&) const noexcept = default;
};

} // namespace minidb::common

template <>
struct std::hash<minidb::common::PageId> {
    std::size_t operator()(const minidb::common::PageId& id) const noexcept {
        return std::hash<minidb::common::PageIdValue>{}(id.value);
    }
};