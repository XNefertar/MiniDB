#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"
#include "minidb/common/types.h"
#include "minidb/storage/page_layout.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace minidb::storage {

inline constexpr std::size_t kRecordHeaderSize = 32;
inline constexpr std::size_t kMaxTuplePayloadSize =
    layout::kMaxRecordLength - kRecordHeaderSize;
inline constexpr std::uint32_t kRecordFlagDeleted = 1u << 0;

// Fixed 32 B header prepended to every stored tuple version (little-endian).
struct RecordHeader {
    common::CommitTs begin_ts{0};
    common::CommitTs end_ts{0};
    common::PageId prev_version_page_id{};
    std::uint32_t prev_version_slot_id{0};
    std::uint32_t flags{0};

    bool IsDeleted() const noexcept {
        return (flags & kRecordFlagDeleted) != 0;
    }

    void SetDeleted() noexcept { flags |= kRecordFlagDeleted; }

    bool HasPrevVersion() const noexcept {
        return prev_version_page_id.valid();
    }

    bool operator==(const RecordHeader&) const noexcept = default;
};

static_assert(sizeof(RecordHeader) == kRecordHeaderSize);
static_assert(offsetof(RecordHeader, begin_ts) == 0);
static_assert(offsetof(RecordHeader, end_ts) == 8);
static_assert(offsetof(RecordHeader, prev_version_page_id) == 16);
static_assert(offsetof(RecordHeader, prev_version_slot_id) == 24);
static_assert(offsetof(RecordHeader, flags) == 28);

void EncodeRecordHeader(std::uint8_t* dst,
                        const RecordHeader& header) noexcept;
RecordHeader DecodeRecordHeader(const std::uint8_t* src) noexcept;

// A stored row version: RecordHeader + schema-encoded row payload bytes.
// Phase 1 treats the row payload as opaque bytes; schema-aware encoding is
// added with the catalog/SQL layer in Phase 2.
class Tuple {
public:
    Tuple() = default;

    explicit Tuple(std::span<const std::uint8_t> payload,
                   RecordHeader header = {});

    const RecordHeader& Header() const noexcept { return _header; }
    void SetHeader(const RecordHeader& header) noexcept { _header = header; }

    std::span<const std::uint8_t> Payload() const noexcept {
        return std::span<const std::uint8_t>(_payload.data(), _payload.size());
    }

    bool IsDeleted() const noexcept { return _header.IsDeleted(); }
    std::size_t PayloadSize() const noexcept { return _payload.size(); }
    std::size_t EncodedSize() const noexcept {
        return kRecordHeaderSize + _payload.size();
    }

    // Serializes RecordHeader + payload in documented little-endian layout.
    common::Status EncodeTo(std::vector<std::uint8_t>& out) const;
    common::Result<std::vector<std::uint8_t>> Encode() const;

    static common::Result<Tuple> Decode(std::span<const std::uint8_t> bytes);

    bool operator==(const Tuple&) const noexcept = default;

private:
    RecordHeader _header{};
    std::vector<std::uint8_t> _payload;
};

}  // namespace minidb::storage
