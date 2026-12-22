#include "file_table.h"

#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace minidb::storage::internal {
namespace {

std::filesystem::path DataFilePath(const std::filesystem::path& root_dir,
                                   std::uint32_t file_id) {
    return root_dir / ("data_" + std::to_string(file_id) + ".db");
}

}  // namespace

struct FileTable::Impl {
    Impl(std::filesystem::path dir, IoBackend* backend)
        : root_dir(std::move(dir)), io(backend) {}

    std::filesystem::path root_dir;
    IoBackend* io;
    std::mutex mutex;
    std::unordered_map<std::uint32_t, std::shared_ptr<DataFile>> files;
};

FileTable::FileTable(std::filesystem::path root_dir, IoBackend* io)
    : _impl(std::make_unique<Impl>(std::move(root_dir), io)) {}

FileTable::~FileTable() {
    (void)CloseAll();
}

common::Result<std::shared_ptr<DataFile>> FileTable::OpenOrGet(
    std::uint32_t file_id, bool create) {
    if (file_id == 0) {
        return common::Status::InvalidArgument(
            "data file id must be non-zero");
    }

    {
        std::lock_guard lock(_impl->mutex);
        const auto it = _impl->files.find(file_id);
        if (it != _impl->files.end()) {
            return it->second;
        }
    }

    const auto path = DataFilePath(_impl->root_dir, file_id);
    auto open_result =
        _impl->io->OpenFile(path, create, /*read_only=*/false);
    if (!open_result.ok()) {
        return open_result.status();
    }

    std::lock_guard lock(_impl->mutex);
    const auto existing = _impl->files.find(file_id);
    if (existing != _impl->files.end()) {
        (void)_impl->io->CloseFile(open_result.value());
        return existing->second;
    }

    auto file = std::make_shared<DataFile>(
        DataFile{file_id, path, open_result.value()});
    _impl->files.emplace(file_id, file);
    return file;
}

common::Status FileTable::CloseAll() {
    std::vector<std::shared_ptr<DataFile>> files;
    {
        std::lock_guard lock(_impl->mutex);
        files.reserve(_impl->files.size());
        for (auto& entry : _impl->files) {
            files.push_back(std::move(entry.second));
        }
        _impl->files.clear();
    }

    common::Status first_error = common::Status::Ok();
    for (const auto& file : files) {
        if (file->fd < 0) {
            continue;
        }
        const int fd = file->fd;
        file->fd = -1;
        const auto status = _impl->io->CloseFile(fd);
        if (!status.ok() && first_error.ok()) {
            first_error = status;
        }
    }
    return first_error;
}

common::Status FileTable::SyncAllFiles() {
    std::vector<std::shared_ptr<DataFile>> files;
    {
        std::lock_guard lock(_impl->mutex);
        files.reserve(_impl->files.size());
        for (const auto& entry : _impl->files) {
            files.push_back(entry.second);
        }
    }

    common::Status first_error = common::Status::Ok();
    for (const auto& file : files) {
        if (file->fd < 0) {
            continue;
        }
        const auto status = _impl->io->Fdatasync(file->fd);
        if (!status.ok() && first_error.ok()) {
            first_error = status;
        }
    }
    return first_error;
}

}  // namespace minidb::storage::internal
