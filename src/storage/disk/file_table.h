#pragma once

#include "io_backend.h"

#include "minidb/common/result.h"
#include "minidb/common/status.h"

#include <cstdint>
#include <filesystem>
#include <memory>

namespace minidb::storage::internal {

struct DataFile {
    std::uint32_t file_id{0};
    std::filesystem::path path;
    int fd{-1};
};

// Owns data-file handles and maps file_id to an open file.
class FileTable {
public:
    FileTable(std::filesystem::path root_dir, IoBackend* io);
    ~FileTable();
    FileTable(const FileTable&) = delete;
    FileTable& operator=(const FileTable&) = delete;

    common::Result<std::shared_ptr<DataFile>> OpenOrGet(
        std::uint32_t file_id, bool create = true);
    common::Status CloseAll();
    common::Status SyncAllFiles();

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

}  // namespace minidb::storage::internal
