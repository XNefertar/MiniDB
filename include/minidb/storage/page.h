#pragma once

#include "minidb/common/types.h"
#include "minidb/storage/page_layout.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

namespace minidb::storage {

inline constexpr std::size_t kPageSize = layout::kPageSize;
inline constexpr std::uint8_t kPageFormatVersion = 1;

inline constexpr std::uint16_t kPageFlagDirty = 1u << 0;
inline constexpr std::uint16_t kPageFlagCompacted = 1u << 1;

enum class PageType : std::uint16_t {
    kData = 1,
    kBTreeLeaf = 2,
    kBTreeInternal = 3,
    kMeta = 4,
    kFreeList = 5,
    kSystem = 6,
};

struct PageHeader {
    common::PageIdValue page_id{0};
    common::LSN page_lsn{0};
    PageType page_type{PageType::kData};
    std::uint16_t flags{0};
    std::uint16_t slot_count{0};
    std::uint16_t free_space_offset{0};
    std::uint8_t format_version{0};
    std::uint8_t reserved[3]{0, 0, 0};
    std::uint32_t checksum{0};
};

static_assert(std::endian::native == std::endian::little,
              "PageHeader layout assumes a little-endian host");
static_assert(sizeof(PageHeader) == layout::kPageHeaderSize);
static_assert(offsetof(PageHeader, page_id) == 0);
static_assert(offsetof(PageHeader, page_lsn) == 8);
static_assert(offsetof(PageHeader, page_type) == 16);
static_assert(offsetof(PageHeader, flags) == 18);
static_assert(offsetof(PageHeader, slot_count) == 20);
static_assert(offsetof(PageHeader, free_space_offset) == 22);
static_assert(offsetof(PageHeader, format_version) == 24);
static_assert(offsetof(PageHeader, reserved) == 25);
static_assert(offsetof(PageHeader, checksum) == 28);

class Page {
public:
    static constexpr std::size_t kPageSize = storage::kPageSize;

    Page() noexcept = default;

    void Init(PageType type, common::PageId page_id = {}) noexcept;

    std::span<std::uint8_t> Data() noexcept;
    std::span<const std::uint8_t> Data() const noexcept;

    PageHeader& Header() noexcept;
    const PageHeader& Header() const noexcept;

    common::PageId PageId() const noexcept;
    void SetPageId(common::PageId page_id) noexcept;

    common::LSN PageLsn() const noexcept;
    void SetPageLsn(common::LSN lsn) noexcept;

    std::uint32_t Checksum() const noexcept;
    std::uint32_t ComputeChecksum() const noexcept;
    void UpdateChecksum() noexcept;
    bool VerifyChecksum() const noexcept;

    void MarkDirty() noexcept;
    void ClearDirty() noexcept;
    bool IsDirty() const noexcept;

private:
    alignas(PageHeader) std::array<std::uint8_t, layout::kPageSize> _data{};
};

static_assert(sizeof(Page) == layout::kPageSize);

}  // namespace minidb::storage