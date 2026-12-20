#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"
#include "minidb/common/types.h"
#include "minidb/storage/page.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace minidb::storage {

inline constexpr std::size_t kDiskPageSize = 16 * 1024;
inline constexpr std::uint32_t kMaxPagesPerFile = 65536;

struct DiskManagerOptions {
    std::filesystem::path data_dir;
    common::ShardId shard_id{0};
    std::uint32_t max_open_files{256};
    bool verify_page_checksum{true};
    bool preallocate{false};
    std::uint64_t preallocate_bytes{0};
};

struct PageIdStats {
    std::uint32_t file_count{0};
    std::uint64_t total_pages{0};
    std::uint64_t allocated_pages{0};
    std::uint64_t free_pages{0};
    std::uint64_t data_bytes{0};
    std::uint64_t read_ops{0};
    std::uint64_t write_ops{0};
    std::uint64_t sync_ops{0};
    std::uint64_t io_errors{0};
};

// Thread-safe physical page store for a single shard.
// Lifecycle: DiskManager must outlive BufferPoolManager and all PageGuards.
class DiskManager {
public:
    static common::Result<std::unique_ptr<DiskManager>> Open(
        const DiskManagerOptions& options);

    virtual ~DiskManager() = default;

    virtual common::Result<Page> ReadPage(common::PageId id) = 0;
    virtual common::Status WritePage(common::PageId id, const Page& page) = 0;

    virtual common::Result<common::PageId> AllocatePage() = 0;
    virtual common::Status FreePage(common::PageId id) = 0;

    virtual common::Status SyncFile(std::uint32_t file_id) = 0;
    virtual common::Status SyncAll() = 0;
    virtual common::Result<PageIdStats> Stats() const = 0;
    virtual common::Status Close() = 0;

    // RecoveryManager-only hook: claim a page before redoing its WAL records
    // so the allocator cannot reuse it after recovery.
    virtual common::Status ClaimPageForRecovery(common::PageId id) = 0;
};

}  // namespace minidb::storage
