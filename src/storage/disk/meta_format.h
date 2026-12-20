#pragma once

#include "minidb/common/result.h"
#include "minidb/common/types.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace minidb::storage::internal {

inline constexpr std::uint32_t kMetaMagic = 0x4D44444Du;  // "MDDM"
inline constexpr std::uint16_t kMetaFormatVersion = 1;
inline constexpr std::size_t kMetaSlotCount = 2;

struct MetaFileEntry {
    std::uint32_t file_id{0};
    std::uint32_t page_count{0};
};

struct MetaSnapshot {
    std::uint16_t flags{0};
    common::ShardId shard_id{0};
    std::uint64_t generation{0};
    std::uint32_t next_file_id{1};
    std::vector<MetaFileEntry> files;
    std::vector<common::PageId> free_pages;
};

class MetaCodec {
public:
    static common::Result<std::vector<std::uint8_t>> Encode(
        const MetaSnapshot& snapshot);
    static common::Result<MetaSnapshot> Decode(
        std::span<const std::uint8_t> bytes);
};

}  // namespace minidb::storage::internal
