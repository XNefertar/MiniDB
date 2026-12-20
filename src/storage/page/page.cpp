#include "minidb/storage/page.h"

#include "minidb/common/crc32c.h"

#include <cstring>

namespace minidb::storage {

void Page::Init(PageType type, common::PageId page_id) noexcept {
    _data.fill(0);
    auto& header = Header();
    header.page_id = page_id.value;
    header.page_lsn = 0;
    header.page_type = type;
    header.flags = 0;
    header.slot_count = 0;
    header.free_space_offset = static_cast<std::uint16_t>(layout::kPageSize);
    header.format_version = kPageFormatVersion;
    header.reserved[0] = 0;
    header.reserved[1] = 0;
    header.reserved[2] = 0;
    UpdateChecksum();
}

std::span<std::uint8_t> Page::Data() noexcept {
    return std::span<std::uint8_t>(_data.data(), _data.size());
}

std::span<const std::uint8_t> Page::Data() const noexcept {
    return std::span<const std::uint8_t>(_data.data(), _data.size());
}

PageHeader& Page::Header() noexcept {
    return *reinterpret_cast<PageHeader*>(_data.data());
}

const PageHeader& Page::Header() const noexcept {
    return *reinterpret_cast<const PageHeader*>(_data.data());
}

common::PageId Page::PageId() const noexcept {
    return common::PageId{Header().page_id};
}

void Page::SetPageId(common::PageId page_id) noexcept {
    Header().page_id = page_id.value;
}

common::LSN Page::PageLsn() const noexcept {
    return Header().page_lsn;
}

void Page::SetPageLsn(common::LSN lsn) noexcept {
    Header().page_lsn = lsn;
}

std::uint32_t Page::Checksum() const noexcept {
    return Header().checksum;
}

std::uint32_t Page::ComputeChecksum() const noexcept {
    const auto bytes = Data();
    common::Crc32c crc;
    crc.Update(bytes.first(offsetof(PageHeader, checksum)));
    crc.Update(bytes.subspan(layout::kPageHeaderSize));
    return crc.Value();
}

void Page::UpdateChecksum() noexcept {
    Header().checksum = ComputeChecksum();
}

bool Page::VerifyChecksum() const noexcept {
    return Checksum() == ComputeChecksum();
}

void Page::MarkDirty() noexcept {
    Header().flags |= kPageFlagDirty;
}

void Page::ClearDirty() noexcept {
    Header().flags &= static_cast<std::uint16_t>(~kPageFlagDirty);
}

bool Page::IsDirty() const noexcept {
    return (Header().flags & kPageFlagDirty) != 0;
}

}  // namespace minidb::storage
