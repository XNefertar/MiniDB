#include "posix_disk_manager.h"

#include "file_table.h"
#include "io_backend.h"
#include "meta_format.h"
#include "meta_store.h"
#include "page_allocator.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <memory>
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

MetaSnapshot ToMetaSnapshot(const PageAllocatorState& state,
                            common::ShardId shard_id,
                            std::uint64_t generation) {
    MetaSnapshot snapshot;
    snapshot.flags = 0;
    snapshot.shard_id = shard_id;
    snapshot.generation = generation;
    snapshot.next_file_id = state.next_file_id;
    snapshot.files.reserve(state.files.size());
    for (const auto& file : state.files) {
        snapshot.files.push_back(
            MetaFileEntry{file.file_id, file.page_count});
    }
    snapshot.free_pages = state.free_pages;
    return snapshot;
}

std::uint32_t FindFilePageCount(const PageAllocatorState& state,
                                std::uint32_t file_id) {
    for (const auto& file : state.files) {
        if (file.file_id == file_id) {
            return file.page_count;
        }
    }
    return 0;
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

    common::Status EnsureOpenLocked() const {
        if (closed) {
            return common::Status::InvalidArgument(
                "disk manager is closed");
        }
        return common::Status::Ok();
    }

    common::Status PersistStateLocked(const PageAllocatorState& state) {
        if (meta_generation == std::numeric_limits<std::uint64_t>::max()) {
            return common::Status::Error(
                common::ErrorCode::kResourceExhausted,
                "metadata generation overflow");
        }
        const auto snapshot =
            ToMetaSnapshot(state, options.shard_id, meta_generation + 1);
        const auto status = meta_store.Persist(snapshot);
        if (status.ok()) {
            meta_generation = snapshot.generation;
        }
        return status;
    }

    common::Result<std::shared_ptr<DataFile>> OpenFileLocked(
        std::uint32_t file_id,
        bool create) {
        auto result = file_table.OpenOrGet(file_id, create);
        if (!result.ok()) {
            ++io_stats.io_errors;
        }
        return result;
    }

    common::Status ResizeFileLocked(const std::shared_ptr<DataFile>& file,
                                    std::uint64_t required_size) {
        auto status = io.Truncate(file->fd, required_size);
        if (!status.ok()) {
            ++io_stats.io_errors;
            return status;
        }
        status = io.Fdatasync(file->fd);
        ++io_stats.sync_ops;
        if (!status.ok()) {
            ++io_stats.io_errors;
        }
        return status;
    }

    DiskManagerOptions options;
    PosixIoBackend io;
    MetaStore meta_store;
    FileTable file_table;
    PageAllocator allocator;
    mutable std::mutex mutex;
    PageIdStats io_stats;
    std::uint64_t meta_generation{0};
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

    impl.meta_generation = snapshot.generation;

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

common::Result<Page> PosixDiskManager::ReadPage(common::PageId id) {
    auto& impl = *_impl;
    std::shared_ptr<DataFile> file;
    std::uint64_t offset = 0;
    {
        std::lock_guard lock(impl.mutex);
        const auto open_status = impl.EnsureOpenLocked();
        if (!open_status.ok()) {
            return open_status;
        }
        const auto validate_status = impl.allocator.ValidateAllocated(id);
        if (!validate_status.ok()) {
            return validate_status;
        }
        auto open_result = impl.OpenFileLocked(id.file_id(),
                                               /*create=*/false);
        if (!open_result.ok()) {
            return open_result.status();
        }
        file = std::move(open_result).value();
        offset = static_cast<std::uint64_t>(id.page_no()) *
                 static_cast<std::uint64_t>(kDiskPageSizeBytes);
    }

    Page page;
    auto read_result = impl.io.Pread(file->fd, page.Data(), offset);
    const bool io_failed = !read_result.ok();
    const std::size_t bytes_read =
        read_result.ok() ? read_result.value() : std::size_t{0};

    {
        std::lock_guard lock(impl.mutex);
        ++impl.io_stats.read_ops;
        if (io_failed || bytes_read != kDiskPageSizeBytes) {
            ++impl.io_stats.io_errors;
        }
    }

    if (io_failed) {
        return read_result.status();
    }
    if (bytes_read != kDiskPageSizeBytes) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "short page read for page id " + std::to_string(id.value));
    }
    if (impl.options.verify_page_checksum && !page.VerifyChecksum()) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "page checksum mismatch for page id " +
                std::to_string(id.value));
    }
    if (page.PageId() != id) {
        return common::Status::Error(
            common::ErrorCode::kPageCorrupted,
            "page header id mismatch for page id " +
                std::to_string(id.value));
    }
    if (page.Header().format_version != kPageFormatVersion) {
        return common::Status::Error(
            common::ErrorCode::kUnsupportedVersion,
            "unsupported page format version for page id " +
                std::to_string(id.value));
    }
    return page;
}

common::Status PosixDiskManager::WritePage(common::PageId id,
                                           const Page& page) {
    auto& impl = *_impl;
    std::shared_ptr<DataFile> file;
    std::uint64_t offset = 0;
    {
        std::lock_guard lock(impl.mutex);
        const auto open_status = impl.EnsureOpenLocked();
        if (!open_status.ok()) {
            return open_status;
        }
        const auto validate_status = impl.allocator.ValidateAllocated(id);
        if (!validate_status.ok()) {
            return validate_status;
        }
        if (page.PageId() != id) {
            return common::Status::InvalidArgument(
                "page header page_id does not match target page id");
        }
        if (page.Header().format_version != kPageFormatVersion) {
            return common::Status::Error(
                common::ErrorCode::kUnsupportedVersion,
                "unsupported page format version");
        }
        if (impl.options.verify_page_checksum && !page.VerifyChecksum()) {
            return common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "page checksum mismatch for page id " +
                    std::to_string(id.value));
        }
        auto open_result = impl.OpenFileLocked(id.file_id(),
                                               /*create=*/false);
        if (!open_result.ok()) {
            return open_result.status();
        }
        file = std::move(open_result).value();
        offset = static_cast<std::uint64_t>(id.page_no()) *
                 static_cast<std::uint64_t>(kDiskPageSizeBytes);
    }

    const auto status = impl.io.Pwrite(file->fd, page.Data(), offset);
    {
        std::lock_guard lock(impl.mutex);
        ++impl.io_stats.write_ops;
        if (!status.ok()) {
            ++impl.io_stats.io_errors;
        }
    }
    return status;
}

common::Result<common::PageId> PosixDiskManager::AllocatePage() {
    auto& impl = *_impl;
    std::lock_guard lock(impl.mutex);
    const auto open_status = impl.EnsureOpenLocked();
    if (!open_status.ok()) {
        return open_status;
    }

    auto before_result = impl.allocator.Snapshot();
    if (!before_result.ok()) {
        return before_result.status();
    }
    PageAllocatorState before = std::move(before_result).value();

    auto allocated = impl.allocator.Allocate();
    if (!allocated.ok()) {
        return allocated.status();
    }
    const auto page_id = allocated.value();

    const auto old_page_count =
        FindFilePageCount(before, page_id.file_id());
    const auto new_page_count = std::max(
        old_page_count,
        static_cast<std::uint32_t>(page_id.page_no() + 1u));
    const bool extended = new_page_count > old_page_count;

    std::shared_ptr<DataFile> file;
    if (extended) {
        auto open_result = impl.OpenFileLocked(page_id.file_id(),
                                               /*create=*/true);
        if (!open_result.ok()) {
            (void)impl.allocator.Restore(std::move(before));
            return open_result.status();
        }
        file = std::move(open_result).value();
        const auto required_size =
            static_cast<std::uint64_t>(new_page_count) *
            static_cast<std::uint64_t>(kDiskPageSizeBytes);
        const auto resize_status =
            impl.ResizeFileLocked(file, required_size);
        if (!resize_status.ok()) {
            (void)impl.allocator.Restore(std::move(before));
            return resize_status;
        }
    }

    auto after_result = impl.allocator.Snapshot();
    if (!after_result.ok()) {
        if (extended) {
            const auto rollback_size =
                static_cast<std::uint64_t>(old_page_count) *
                static_cast<std::uint64_t>(kDiskPageSizeBytes);
            (void)impl.io.Truncate(file->fd, rollback_size);
        }
        (void)impl.allocator.Restore(std::move(before));
        return after_result.status();
    }
    const auto persist_status =
        impl.PersistStateLocked(after_result.value());
    if (!persist_status.ok()) {
        if (extended) {
            const auto rollback_size =
                static_cast<std::uint64_t>(old_page_count) *
                static_cast<std::uint64_t>(kDiskPageSizeBytes);
            (void)impl.io.Truncate(file->fd, rollback_size);
        }
        (void)impl.allocator.Restore(std::move(before));
        return persist_status;
    }
    return page_id;
}

common::Status PosixDiskManager::FreePage(common::PageId id) {
    auto& impl = *_impl;
    std::lock_guard lock(impl.mutex);
    const auto open_status = impl.EnsureOpenLocked();
    if (!open_status.ok()) {
        return open_status;
    }

    auto before_result = impl.allocator.Snapshot();
    if (!before_result.ok()) {
        return before_result.status();
    }
    PageAllocatorState before = std::move(before_result).value();

    const auto free_status = impl.allocator.Free(id);
    if (!free_status.ok()) {
        return free_status;
    }

    auto after_result = impl.allocator.Snapshot();
    if (!after_result.ok()) {
        (void)impl.allocator.Restore(std::move(before));
        return after_result.status();
    }
    const auto persist_status =
        impl.PersistStateLocked(after_result.value());
    if (!persist_status.ok()) {
        (void)impl.allocator.Restore(std::move(before));
        return persist_status;
    }
    return common::Status::Ok();
}

common::Status PosixDiskManager::SyncFile(std::uint32_t file_id) {
    auto& impl = *_impl;
    if (file_id == 0) {
        return common::Status::InvalidArgument(
            "data file id must be non-zero");
    }

    std::shared_ptr<DataFile> file;
    {
        std::lock_guard lock(impl.mutex);
        const auto open_status = impl.EnsureOpenLocked();
        if (!open_status.ok()) {
            return open_status;
        }
        auto state_result = impl.allocator.Snapshot();
        if (!state_result.ok()) {
            return state_result.status();
        }
        bool known = false;
        for (const auto& entry : state_result.value().files) {
            if (entry.file_id == file_id) {
                known = true;
                break;
            }
        }
        if (!known) {
            return common::Status::InvalidArgument(
                "unknown data file id " + std::to_string(file_id));
        }
        auto open_result = impl.OpenFileLocked(file_id, /*create=*/false);
        if (!open_result.ok()) {
            return open_result.status();
        }
        file = std::move(open_result).value();
    }

    const auto status = impl.io.Fdatasync(file->fd);
    {
        std::lock_guard lock(impl.mutex);
        ++impl.io_stats.sync_ops;
        if (!status.ok()) {
            ++impl.io_stats.io_errors;
        }
    }
    return status;
}

common::Status PosixDiskManager::SyncAll() {
    auto& impl = *_impl;
    std::lock_guard lock(impl.mutex);
    const auto open_status = impl.EnsureOpenLocked();
    if (!open_status.ok()) {
        return open_status;
    }

    const auto sync_status = impl.file_table.SyncAllFiles();
    ++impl.io_stats.sync_ops;
    if (!sync_status.ok()) {
        ++impl.io_stats.io_errors;
        return sync_status;
    }

    auto state_result = impl.allocator.Snapshot();
    if (!state_result.ok()) {
        return state_result.status();
    }
    return impl.PersistStateLocked(state_result.value());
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

common::Status PosixDiskManager::ClaimPageForRecovery(common::PageId id) {
    auto& impl = *_impl;
    std::lock_guard lock(impl.mutex);
    const auto open_status = impl.EnsureOpenLocked();
    if (!open_status.ok()) {
        return open_status;
    }

    auto before_result = impl.allocator.Snapshot();
    if (!before_result.ok()) {
        return before_result.status();
    }
    PageAllocatorState before = std::move(before_result).value();
    const auto old_page_count = FindFilePageCount(before, id.file_id());

    const auto claim_status = impl.allocator.ClaimForRecovery(id);
    if (!claim_status.ok()) {
        return claim_status;
    }

    const auto new_page_count = std::max(
        old_page_count,
        static_cast<std::uint32_t>(id.page_no() + 1u));
    const bool extended = new_page_count > old_page_count;

    std::shared_ptr<DataFile> file;
    if (extended) {
        auto open_result = impl.OpenFileLocked(id.file_id(),
                                               /*create=*/true);
        if (!open_result.ok()) {
            (void)impl.allocator.Restore(std::move(before));
            return open_result.status();
        }
        file = std::move(open_result).value();
        const auto required_size =
            static_cast<std::uint64_t>(new_page_count) *
            static_cast<std::uint64_t>(kDiskPageSizeBytes);
        const auto resize_status =
            impl.ResizeFileLocked(file, required_size);
        if (!resize_status.ok()) {
            (void)impl.allocator.Restore(std::move(before));
            return resize_status;
        }
    }

    auto after_result = impl.allocator.Snapshot();
    if (!after_result.ok()) {
        if (extended) {
            const auto rollback_size =
                static_cast<std::uint64_t>(old_page_count) *
                static_cast<std::uint64_t>(kDiskPageSizeBytes);
            (void)impl.io.Truncate(file->fd, rollback_size);
        }
        (void)impl.allocator.Restore(std::move(before));
        return after_result.status();
    }
    const auto persist_status =
        impl.PersistStateLocked(after_result.value());
    if (!persist_status.ok()) {
        if (extended) {
            const auto rollback_size =
                static_cast<std::uint64_t>(old_page_count) *
                static_cast<std::uint64_t>(kDiskPageSizeBytes);
            (void)impl.io.Truncate(file->fd, rollback_size);
        }
        (void)impl.allocator.Restore(std::move(before));
        return persist_status;
    }
    return common::Status::Ok();
}

}  // namespace minidb::storage::internal
