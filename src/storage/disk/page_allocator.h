#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"
#include "minidb/common/types.h"
#include "minidb/storage/disk_manager.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace minidb::storage::internal {

struct FileAllocationInfo {
    std::uint32_t file_id{0};
    std::uint32_t page_count{0};
};

struct PageAllocatorState {
    std::uint32_t next_file_id{1};
    std::vector<FileAllocationInfo> files;
    std::vector<common::PageId> free_pages;
};

// In-memory page allocation state: per-file high-water marks and free list.
class PageAllocator {
public:
    PageAllocator();
    ~PageAllocator();
    PageAllocator(const PageAllocator&) = delete;
    PageAllocator& operator=(const PageAllocator&) = delete;

    common::Result<common::PageId> Allocate();
    common::Status Free(common::PageId id);
    common::Status ClaimForRecovery(common::PageId id);
    common::Status ValidateAllocated(common::PageId id,
                                     bool reject_free = true) const;

    common::Result<PageAllocatorState> Snapshot() const;
    common::Status Restore(PageAllocatorState state);
    common::Result<PageIdStats> Stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

}  // namespace minidb::storage::internal
