#include "minidb/storage/disk_manager.h"

#include "posix_disk_manager.h"

namespace minidb::storage {

common::Result<std::unique_ptr<DiskManager>> DiskManager::Open(
    const DiskManagerOptions& options) {
    return internal::PosixDiskManager::Open(options);
}

}  // namespace minidb::storage
