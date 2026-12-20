#include "posix_disk_manager.h"

#include "file_table.h"
#include "io_backend.h"
#include "meta_format.h"
#include "meta_store.h"
#include "page_allocator.h"

#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>

namespace minidb::storage::internal {
namespace {

constexpr std::size_t kDiskPageSizeBytes = kDiskPageSize;

std::filesystem::path DataFilePath(const std::filesystem::path& data_dir,
                                   std::uint32_t file_id) {
    return data_dir / ("data_" + std::to_string(file_id) + ".db");
}

common::Status ValidateOptions(const DiskManagerOptions& options) {
    if (options.data_dir.empty()) {
        return common::Status::InvalidArgument(
            "DiskManagerOptions::data_dir must not be empty");
    }
    if (options.max_open_files == 0) {
        return common::Status::InvalidArgument(
            "DiskManagerOptions::max_open_files must be non-zero");
    }
    return common::Status::Ok();
}

PageAllocatorState ToAllocatorState(const MetaSnapshot& snapshot) {
    PageAllocatorState state;
    state.next_file_id = snapshot.next_file_id;
    state.files.reserve(snapshot.files.size());
    for (const auto& file : snapshot.files) {
        state.files.push_back(
            FileAllocationInfo{file.file_id, file.page_count});
    }
    state.free_pages = snapshot.free_pages;
    return state;
}

common::Status ValidateDataFiles(const DiskManagerOptions& options,
                                 const MetaSnapshot& snapshot) {
    for (const auto& file : snapshot.files) {
        const auto path = DataFilePath(options.data_dir, file.file_id);
        const auto expected_size =
            static_cast<std::uint64_t>(file.page_count) *
            static_cast<std::uint64_t>(kDiskPageSizeBytes);

        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) {
            return common::Status::IOError(
                "failed to stat data file '" + path.string() + "': " +
                    ec.message(),
                ec.value());
        }
        if (!exists) {
            if (file.page_count == 0) {
                continue;
            }
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "metadata references missing data file '" + path.string() +
                    "'");
        }

        const bool is_regular = std::filesystem::is_regular_file(path, ec);
        if (ec || !is_regular) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "data file path is not a regular file: '" + path.string() +
                    "'");
        }

        const auto actual_size = std::filesystem::file_size(path, ec);
        if (ec) {
            return common::Status::IOError(
                "failed to read size of data file '" + path.string() +
                    "': " + ec.message(),
                ec.value());
        }
        if (static_cast<std::uint64_t>(actual_size) != expected_size) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "data file size mismatch for '" + path.string() + "'");
        }
    }
    return common::Status::Ok();
}

}  // namespace

struct PosixDiskManager::Impl {
    explicit Impl(const DiskManagerOptions& opts)
        : options(opts),
          io(),
          meta_store(opts.data_dir, &io),
          file_table(opts.data_dir, &io),
          allocator() {}

    DiskManagerOptions options;
    PosixIoBackend io;
    MetaStore meta_store;
    FileTable file_table;
    PageAllocator allocator;
    mutable std::mutex mutex;
    PageIdStats io_stats;
    bool closed{false};
};

PosixDiskManager::PosixDiskManager(const DiskManagerOptions& options)
    : _impl(std::make_unique<Impl>(options)) {}

PosixDiskManager::~PosixDiskManager() = default;

common::Result<std::unique_ptr<DiskManager>> PosixDiskManager::Open(
    const DiskManagerOptions& options) {
    // 校验 options 合法性
    const auto options_status = ValidateOptions(options);
    if (!options_status.ok()) {
        return options_status;
    }

    std::error_code ec;
    std::filesystem::create_directories(options.data_dir, ec);
    if (ec) {
        return common::Status::IOError(
            "failed to create data directory '" + options.data_dir.string() +
                "': " + ec.message(),
            ec.value());
    }
    if (!std::filesystem::is_directory(options.data_dir, ec) || ec) {
        return common::Status::InvalidArgument(
            "data directory path is not a directory: '" +
            options.data_dir.string() + "'");
    }

    auto manager = std::unique_ptr<PosixDiskManager>(
        new PosixDiskManager(options));
    auto& impl = *manager->_impl;

    auto loaded = impl.meta_store.Load();
    MetaSnapshot snapshot;
    if (loaded.ok()) {
        snapshot = std::move(loaded).value();
        if (snapshot.shard_id != options.shard_id) {
            return common::Status::InvalidArgument(
                "metadata shard_id does not match options.shard_id");
        }
    } else if (loaded.status().code() == common::ErrorCode::kNotFound) {
        snapshot = MetaSnapshot{};
        snapshot.flags = 0;
        snapshot.shard_id = options.shard_id;
        snapshot.generation = 1;
        snapshot.next_file_id = 1;
        const auto persist_status = impl.meta_store.Persist(snapshot);
        if (!persist_status.ok()) {
            return persist_status;
        }
    } else {
        return loaded.status();
    }

    const auto restore_status =
        impl.allocator.Restore(ToAllocatorState(snapshot));
    if (!restore_status.ok()) {
        return restore_status;
    }

    const auto files_status = ValidateDataFiles(options, snapshot);
    if (!files_status.ok()) {
        return files_status;
    }

    std::unique_ptr<DiskManager> result = std::move(manager);
    return result;
}

common::Result<Page> PosixDiskManager::ReadPage(common::PageId) {
    // TODO: validate PageId, read 16 KiB page, verify checksum.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::ReadPage is not implemented");
}

common::Status PosixDiskManager::WritePage(common::PageId, const Page&) {
    // TODO: validate PageId and write 16 KiB page with pwrite.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::WritePage is not implemented");
}

common::Result<common::PageId> PosixDiskManager::AllocatePage() {
    // TODO: allocate/reuse page and return its PageId.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::AllocatePage is not implemented");
}

common::Status PosixDiskManager::FreePage(common::PageId) {
    // TODO: return page to allocator free list.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::FreePage is not implemented");
}

common::Status PosixDiskManager::SyncFile(std::uint32_t) {
    // TODO: fdatasync the specified data file.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::SyncFile is not implemented");
}

common::Status PosixDiskManager::SyncAll() {
    // TODO: sync data files and persist allocator metadata.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::SyncAll is not implemented");
}

common::Result<PageIdStats> PosixDiskManager::Stats() const {
    std::lock_guard lock(_impl->mutex);
    auto allocation_stats = _impl->allocator.Stats();
    if (!allocation_stats.ok()) {
        return allocation_stats.status();
    }
    auto stats = allocation_stats.value();
    stats.read_ops = _impl->io_stats.read_ops;
    stats.write_ops = _impl->io_stats.write_ops;
    stats.sync_ops = _impl->io_stats.sync_ops;
    stats.io_errors = _impl->io_stats.io_errors;
    return stats;
}

common::Status PosixDiskManager::Close() {
    std::lock_guard lock(_impl->mutex);
    if (_impl->closed) {
        return common::Status::Ok();
    }
    _impl->closed = true;
    return _impl->file_table.CloseAll();
}

common::Status PosixDiskManager::ClaimPageForRecovery(common::PageId) {
    // TODO: claim page and remove it from free list.
    return common::Status::Error(
        common::ErrorCode::kUnimplemented,
        "PosixDiskManager::ClaimPageForRecovery is not implemented");
}

}  // namespace minidb::storage::internal
