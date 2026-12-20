#pragma once

#include "minidb/storage/disk_manager.h"

#include <memory>

namespace minidb::storage::internal {

// Concrete POSIX-backed implementation skeleton.
class PosixDiskManager final : public DiskManager {
public:
    explicit PosixDiskManager(const DiskManagerOptions& options);
    ~PosixDiskManager() override;

    static common::Result<std::unique_ptr<DiskManager>> Open(
        const DiskManagerOptions& options);

    common::Result<Page> ReadPage(common::PageId id) override;
    common::Status WritePage(common::PageId id, const Page& page) override;

    common::Result<common::PageId> AllocatePage() override;
    common::Status FreePage(common::PageId id) override;

    common::Status SyncFile(std::uint32_t file_id) override;
    common::Status SyncAll() override;
    common::Result<PageIdStats> Stats() const override;
    common::Status Close() override;

    common::Status ClaimPageForRecovery(common::PageId id) override;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

}  // namespace minidb::storage::internal
