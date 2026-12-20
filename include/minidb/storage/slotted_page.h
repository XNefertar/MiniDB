#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"
#include "minidb/common/types.h"
#include "minidb/storage/page.h"
#include "minidb/storage/page_layout.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace minidb::storage {

// View over a Page implementing the slotted-page record layout.
// Callers must hold an exclusive page latch for all mutating operations.
class SlottedPage {
public:
    explicit SlottedPage(Page& page) noexcept;

    static void Init(Page& page, common::PageId page_id = {}) noexcept;

    common::Result<common::RID> Insert(
        std::span<const std::uint8_t> record);
    common::Result<std::span<const std::uint8_t>> Get(
        common::RID rid) const;
    common::Status Update(common::RID rid,
                          std::span<const std::uint8_t> record);
    common::Status Delete(common::RID rid);
    common::Status Compact();

    common::Status Validate() const;

    std::uint32_t SlotCount() const noexcept;
    std::uint32_t LiveSlotCount() const noexcept;
    bool IsDeleted(std::uint32_t slot_id) const noexcept;

    std::size_t ContiguousFreeSpace() const noexcept;
    std::size_t TotalFreeSpace() const noexcept;
    std::size_t FreeSpace() const noexcept;

private:
    common::Status ValidateHeader() const;
    common::Status ValidateRid(common::RID rid,
                               std::uint32_t& slot_index) const;
    common::Status LiveBytes(std::size_t& total) const;
    bool NeedsCompactFor(std::size_t new_slot_count,
                         std::size_t record_length) const noexcept;
    void CompactRecords() noexcept;
    void StoreSlot(std::uint32_t slot_id,
                   const layout::Slot& slot) noexcept;
    layout::Slot LoadSlot(std::uint32_t slot_id) const noexcept;

    Page* _page{nullptr};
};

}  // namespace minidb::storage