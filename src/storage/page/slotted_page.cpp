#include "minidb/storage/slotted_page.h"

#include "minidb/common/endian.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace minidb::storage {
namespace {

constexpr std::size_t kSlotDirectoryEndFrom(std::size_t slot_count) noexcept {
    return layout::kSlotDirectoryOffset + slot_count * layout::kSlotSize;
}

std::uint16_t ToU16(std::size_t value) noexcept {
    return static_cast<std::uint16_t>(value);
}

}  // namespace

SlottedPage::SlottedPage(Page& page) noexcept : _page(&page) {}

void SlottedPage::Init(Page& page, common::PageId page_id) noexcept {
    page.Init(PageType::kData, page_id);
    page.Header().slot_count = 0;
    page.Header().free_space_offset =
        static_cast<std::uint16_t>(layout::kPageSize);
    page.UpdateChecksum();
}

layout::Slot SlottedPage::LoadSlot(std::uint32_t slot_id) const noexcept {
    const auto data = _page->Data();
    const auto* base = data.data() + layout::kSlotDirectoryOffset +
                       static_cast<std::size_t>(slot_id) * layout::kSlotSize;
    layout::Slot slot;
    slot.offset = common::DecodeLittleEndian<std::uint16_t>(base + 0);
    slot.length = common::DecodeLittleEndian<std::uint16_t>(base + 2);
    slot.flags = common::DecodeLittleEndian<std::uint16_t>(base + 4);
    slot.reserved = common::DecodeLittleEndian<std::uint16_t>(base + 6);
    return slot;
}

void SlottedPage::StoreSlot(std::uint32_t slot_id,
                            const layout::Slot& slot) noexcept {
    const auto data = _page->Data();
    auto* base = data.data() + layout::kSlotDirectoryOffset +
                 static_cast<std::size_t>(slot_id) * layout::kSlotSize;
    common::EncodeLittleEndian(base + 0, slot.offset);
    common::EncodeLittleEndian(base + 2, slot.length);
    common::EncodeLittleEndian(base + 4, slot.flags);
    common::EncodeLittleEndian(base + 6, slot.reserved);
}

common::Status SlottedPage::ValidateHeader() const {
    const auto& header = _page->Header();
    if (header.format_version != kPageFormatVersion) {
        return common::Status::Error(
            common::ErrorCode::kUnsupportedVersion,
            "unsupported slotted page format version");
    }
    if (header.page_type != PageType::kData) {
        return common::Status::InvalidArgument(
            "slotted page requires a data page");
    }
    if (header.slot_count > layout::kMaxSlotCount) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     "slot count exceeds page capacity");
    }
    const auto directory_end =
        kSlotDirectoryEndFrom(header.slot_count);
    if (directory_end > layout::kPageSize ||
        header.free_space_offset < directory_end ||
        header.free_space_offset > layout::kPageSize) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     "page free space offset is invalid");
    }
    return common::Status::Ok();
}

common::Status SlottedPage::ValidateRid(
    common::RID rid, std::uint32_t& slot_index) const {
    const auto page_id = common::PageId{_page->Header().page_id};
    if (rid.page_id != page_id) {
        return common::Status::InvalidArgument(
            "RID page id does not match page");
    }
    if (rid.slot_id >= _page->Header().slot_count) {
        return common::Status::InvalidArgument(
            "RID slot id is out of range");
    }
    slot_index = rid.slot_id;
    return common::Status::Ok();
}

common::Status SlottedPage::LiveBytes(std::size_t& total) const {
    const auto& header = _page->Header();
    total = 0;
    for (std::uint32_t i = 0; i < header.slot_count; ++i) {
        const auto slot = LoadSlot(i);
        if ((slot.flags & layout::kSlotFlagDeleted) != 0) {
            continue;
        }
        if (slot.length > layout::kMaxRecordLength) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "slot length exceeds maximum record length");
        }
        const auto offset = static_cast<std::size_t>(slot.offset);
        const auto length = static_cast<std::size_t>(slot.length);
        if (offset < header.free_space_offset ||
            offset > layout::kPageSize ||
            length > layout::kPageSize - offset) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "slot record range is outside the page");
        }
        total += length;
    }
    return common::Status::Ok();
}

common::Status SlottedPage::Validate() const {
    const auto header_status = ValidateHeader();
    if (!header_status.ok()) {
        return header_status;
    }
    const auto& header = _page->Header();
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    ranges.reserve(header.slot_count);
    for (std::uint32_t i = 0; i < header.slot_count; ++i) {
        const auto slot = LoadSlot(i);
        if ((slot.flags & layout::kSlotFlagDeleted) != 0) {
            continue;
        }
        if (slot.length > layout::kMaxRecordLength) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "slot length exceeds maximum record length");
        }
        const auto offset = static_cast<std::size_t>(slot.offset);
        const auto length = static_cast<std::size_t>(slot.length);
        if (offset < header.free_space_offset ||
            offset > layout::kPageSize ||
            length > layout::kPageSize - offset) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "slot record range is outside the page");
        }
        if (length > 0) {
            ranges.emplace_back(offset, offset + length);
        }
    }
    std::sort(ranges.begin(), ranges.end());
    for (std::size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].first < ranges[i - 1].second) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "live records overlap on the page");
        }
    }
    return common::Status::Ok();
}

bool SlottedPage::NeedsCompactFor(std::size_t new_slot_count,
                                  std::size_t record_length) const noexcept {
    const auto directory_end = kSlotDirectoryEndFrom(new_slot_count);
    const auto free_offset =
        static_cast<std::size_t>(_page->Header().free_space_offset);
    return free_offset < directory_end ||
           record_length > free_offset - directory_end;
}

void SlottedPage::CompactRecords() noexcept {
    auto& header = _page->Header();
    const auto data = _page->Data();

    struct LiveEntry {
        std::uint32_t slot_id;
        std::uint16_t offset;
        std::uint16_t length;
    };

    // 收集存活记录
    std::vector<LiveEntry> entries;
    entries.reserve(header.slot_count);
    for (std::uint32_t i = 0; i < header.slot_count; ++i) {
        const auto slot = LoadSlot(i);
        if ((slot.flags & layout::kSlotFlagDeleted) != 0) {
            continue;
        }
        entries.push_back(LiveEntry{i, slot.offset, slot.length});
    }

    // 按原 offset 从高到低排序
    std::sort(entries.begin(), entries.end(),
              [](const LiveEntry& lhs, const LiveEntry& rhs) {
                  if (lhs.offset != rhs.offset) {
                      return lhs.offset > rhs.offset;
                  }
                  return lhs.slot_id < rhs.slot_id;
              });

    std::size_t cursor = layout::kPageSize;
    // 从页尾开始重排
    for (const auto& entry : entries) {
        const auto length = static_cast<std::size_t>(entry.length);
        cursor -= length;
        if (length > 0 && cursor != entry.offset) {
            std::memmove(data.data() + cursor,
                         data.data() + entry.offset, length);
        }
        auto slot = LoadSlot(entry.slot_id);
        slot.offset = ToU16(cursor);
        StoreSlot(entry.slot_id, slot);
    }
    header.free_space_offset = ToU16(cursor);
}

common::Result<common::RID> SlottedPage::Insert(
    std::span<const std::uint8_t> record) {
    const auto header_status = ValidateHeader();
    if (!header_status.ok()) {
        return header_status;
    }
    if (record.size() > layout::kMaxRecordLength) {
        return common::Status::Error(
            common::ErrorCode::kRecordTooLarge,
            "record exceeds maximum slotted page record length");
    }

    auto& header = _page->Header();
    if (header.slot_count >= layout::kMaxSlotCount) {
        return common::Status::Error(common::ErrorCode::kNoSpace,
                                     "slotted page has no free slot");
    }

    const auto new_slot_count = header.slot_count + 1;
    const auto directory_end =
        kSlotDirectoryEndFrom(static_cast<std::size_t>(new_slot_count));
    if (directory_end > layout::kPageSize) {
        return common::Status::Error(common::ErrorCode::kNoSpace,
                                     "slotted page slot directory is full");
    }

    std::size_t live_bytes = 0;
    const auto live_status = LiveBytes(live_bytes);
    if (!live_status.ok()) {
        return live_status;
    }
    const auto record_capacity = layout::kPageSize - directory_end;
    if (live_bytes > record_capacity ||
        record.size() > record_capacity - live_bytes) {
        return common::Status::Error(common::ErrorCode::kNoSpace,
                                     "slotted page has insufficient space");
    }

    if (NeedsCompactFor(static_cast<std::size_t>(new_slot_count),
                        record.size())) {
        CompactRecords();
    }

    const auto new_offset = static_cast<std::size_t>(
        header.free_space_offset - record.size());
    if (!record.empty()) {
        const auto data = _page->Data();
        std::memcpy(data.data() + new_offset, record.data(), record.size());
    }

    layout::Slot slot;
    slot.offset = ToU16(new_offset);
    slot.length = ToU16(record.size());
    const auto slot_id = static_cast<std::uint32_t>(header.slot_count);
    StoreSlot(slot_id, slot);
    header.slot_count = ToU16(new_slot_count);
    header.free_space_offset = ToU16(new_offset);

    _page->MarkDirty();
    _page->UpdateChecksum();
    return common::RID{common::PageId{header.page_id}, slot_id};
}

common::Result<std::span<const std::uint8_t>> SlottedPage::Get(
    common::RID rid) const {
    const auto header_status = ValidateHeader();
    if (!header_status.ok()) {
        return header_status;
    }
    std::uint32_t slot_index = 0;
    const auto rid_status = ValidateRid(rid, slot_index);
    if (!rid_status.ok()) {
        return rid_status;
    }
    const auto slot = LoadSlot(slot_index);
    if ((slot.flags & layout::kSlotFlagDeleted) != 0) {
        return common::Status::NotFound("slot has been deleted");
    }
    const auto offset = static_cast<std::size_t>(slot.offset);
    const auto length = static_cast<std::size_t>(slot.length);
    if (slot.length > layout::kMaxRecordLength ||
        offset < _page->Header().free_space_offset ||
        offset > layout::kPageSize ||
        length > layout::kPageSize - offset) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "slot record range is outside the page");
    }
    return std::span<const std::uint8_t>(
        _page->Data().data() + offset, length);
}

common::Status SlottedPage::Update(
    common::RID rid, std::span<const std::uint8_t> record) {
    const auto header_status = ValidateHeader();
    if (!header_status.ok()) {
        return header_status;
    }
    if (record.size() > layout::kMaxRecordLength) {
        return common::Status::Error(
            common::ErrorCode::kRecordTooLarge,
            "record exceeds maximum slotted page record length");
    }
    std::uint32_t slot_index = 0;
    const auto rid_status = ValidateRid(rid, slot_index);
    if (!rid_status.ok()) {
        return rid_status;
    }

    auto& header = _page->Header();
    const auto old_slot = LoadSlot(slot_index);
    if ((old_slot.flags & layout::kSlotFlagDeleted) != 0) {
        return common::Status::NotFound("slot has been deleted");
    }
    const auto old_offset = static_cast<std::size_t>(old_slot.offset);
    const auto old_length = static_cast<std::size_t>(old_slot.length);
    if (old_slot.length > layout::kMaxRecordLength ||
        old_offset < header.free_space_offset ||
        old_offset > layout::kPageSize ||
        old_length > layout::kPageSize - old_offset) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "slot record range is outside the page");
    }

    const auto directory_end = kSlotDirectoryEndFrom(header.slot_count);
    const auto record_capacity = layout::kPageSize - directory_end;
    std::size_t live_bytes = 0;
    const auto live_status = LiveBytes(live_bytes);
    if (!live_status.ok()) {
        return live_status;
    }
    const auto live_without = live_bytes - old_length;
    if (record.size() > record_capacity ||
        live_without > record_capacity - record.size()) {
        return common::Status::Error(
            common::ErrorCode::kNoSpace,
            "slotted page has insufficient space for update");
    }

    if (record.size() <= old_length) {
        if (!record.empty()) {
            const auto data = _page->Data();
            std::memcpy(data.data() + old_offset, record.data(),
                        record.size());
        }
        layout::Slot updated = old_slot;
        updated.length = ToU16(record.size());
        StoreSlot(slot_index, updated);
        _page->MarkDirty();
        _page->UpdateChecksum();
        return common::Status::Ok();
    }

    layout::Slot tombstone;
    tombstone.flags = layout::kSlotFlagDeleted;
    StoreSlot(slot_index, tombstone);

    if (NeedsCompactFor(header.slot_count, record.size())) {
        CompactRecords();
    }

    const auto new_offset = static_cast<std::size_t>(
        header.free_space_offset - record.size());
    {
        const auto data = _page->Data();
        std::memcpy(data.data() + new_offset, record.data(), record.size());
    }
    layout::Slot updated;
    updated.offset = ToU16(new_offset);
    updated.length = ToU16(record.size());
    StoreSlot(slot_index, updated);
    header.free_space_offset = ToU16(new_offset);

    _page->MarkDirty();
    _page->UpdateChecksum();
    return common::Status::Ok();
}

common::Status SlottedPage::Delete(common::RID rid) {
    const auto header_status = ValidateHeader();
    if (!header_status.ok()) {
        return header_status;
    }
    std::uint32_t slot_index = 0;
    const auto rid_status = ValidateRid(rid, slot_index);
    if (!rid_status.ok()) {
        return rid_status;
    }
    const auto old_slot = LoadSlot(slot_index);
    if ((old_slot.flags & layout::kSlotFlagDeleted) != 0) {
        return common::Status::NotFound("slot has been deleted");
    }
    const auto old_offset = static_cast<std::size_t>(old_slot.offset);
    const auto old_length = static_cast<std::size_t>(old_slot.length);
    if (old_slot.length > layout::kMaxRecordLength ||
        old_offset < _page->Header().free_space_offset ||
        old_offset > layout::kPageSize ||
        old_length > layout::kPageSize - old_offset) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "slot record range is outside the page");
    }

    layout::Slot tombstone;
    tombstone.flags = layout::kSlotFlagDeleted;
    StoreSlot(slot_index, tombstone);

    _page->MarkDirty();
    _page->UpdateChecksum();
    return common::Status::Ok();
}

common::Status SlottedPage::Compact() {
    const auto header_status = ValidateHeader();
    if (!header_status.ok()) {
        return header_status;
    }
    std::size_t live_bytes = 0;
    const auto live_status = LiveBytes(live_bytes);
    if (!live_status.ok()) {
        return live_status;
    }
    CompactRecords();
    _page->MarkDirty();
    _page->UpdateChecksum();
    return common::Status::Ok();
}

std::uint32_t SlottedPage::SlotCount() const noexcept {
    return _page->Header().slot_count;
}

std::uint32_t SlottedPage::LiveSlotCount() const noexcept {
    const auto& header = _page->Header();
    if (header.slot_count > layout::kMaxSlotCount) {
        return 0;
    }
    std::uint32_t live = 0;
    for (std::uint32_t i = 0; i < header.slot_count; ++i) {
        if ((LoadSlot(i).flags & layout::kSlotFlagDeleted) == 0) {
            ++live;
        }
    }
    return live;
}

bool SlottedPage::IsDeleted(std::uint32_t slot_id) const noexcept {
    const auto& header = _page->Header();
    if (slot_id >= header.slot_count ||
        header.slot_count > layout::kMaxSlotCount) {
        return false;
    }
    return (LoadSlot(slot_id).flags & layout::kSlotFlagDeleted) != 0;
}

std::size_t SlottedPage::ContiguousFreeSpace() const noexcept {
    const auto& header = _page->Header();
    if (header.slot_count > layout::kMaxSlotCount) {
        return 0;
    }
    const auto directory_end = kSlotDirectoryEndFrom(header.slot_count);
    const auto free_offset =
        static_cast<std::size_t>(header.free_space_offset);
    if (free_offset < directory_end || free_offset > layout::kPageSize) {
        return 0;
    }
    return free_offset - directory_end;
}

std::size_t SlottedPage::TotalFreeSpace() const noexcept {
    const auto& header = _page->Header();
    if (header.slot_count > layout::kMaxSlotCount) {
        return 0;
    }
    std::size_t live_bytes = 0;
    if (!LiveBytes(live_bytes).ok()) {
        return 0;
    }
    const auto directory_end = kSlotDirectoryEndFrom(header.slot_count);
    if (directory_end > layout::kPageSize) {
        return 0;
    }
    const auto record_capacity = layout::kPageSize - directory_end;
    return live_bytes > record_capacity ? 0 : record_capacity - live_bytes;
}

std::size_t SlottedPage::FreeSpace() const noexcept {
    return TotalFreeSpace();
}

}  // namespace minidb::storage