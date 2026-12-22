#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace minidb::storage::internal {

// Thin wrapper around POSIX file operations; injectable for tests and fault
// injection.
class IoBackend {
public:
    virtual ~IoBackend() = default;

    virtual common::Result<int> OpenFile(const std::filesystem::path& path,
                                         bool create,
                                         bool read_only) = 0;
    virtual common::Status CloseFile(int fd) = 0;

    virtual common::Result<std::size_t> Pread(
        int fd, std::span<std::uint8_t> buffer, std::uint64_t offset) = 0;
    virtual common::Status Pwrite(int fd,
                                  std::span<const std::uint8_t> data,
                                  std::uint64_t offset) = 0;
    virtual common::Status Truncate(int fd, std::uint64_t size) = 0;

    virtual common::Status Fdatasync(int fd) = 0;
    virtual common::Status SyncDirectory(
        const std::filesystem::path& path) = 0;
    virtual common::Status Rename(const std::filesystem::path& from,
                                  const std::filesystem::path& to) = 0;
    virtual common::Status Remove(const std::filesystem::path& path) = 0;
};

class PosixIoBackend final : public IoBackend {
public:
    PosixIoBackend() = default;
    ~PosixIoBackend() override = default;

    common::Result<int> OpenFile(const std::filesystem::path& path,
                                 bool create,
                                 bool read_only) override;
    common::Status CloseFile(int fd) override;

    common::Result<std::size_t> Pread(int fd,
                                      std::span<std::uint8_t> buffer,
                                      std::uint64_t offset) override;
    common::Status Pwrite(int fd,
                          std::span<const std::uint8_t> data,
                          std::uint64_t offset) override;
    common::Status Truncate(int fd, std::uint64_t size) override;

    common::Status Fdatasync(int fd) override;
    common::Status SyncDirectory(const std::filesystem::path& path) override;
    common::Status Rename(const std::filesystem::path& from,
                          const std::filesystem::path& to) override;
    common::Status Remove(const std::filesystem::path& path) override;
};

}  // namespace minidb::storage::internal
