#include "io_backend.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace minidb::storage::internal {
namespace {

common::Status PathError(const char* operation,
                         const std::filesystem::path& path,
                         int error) {
    std::string message{operation};
    message += " '";
    message += path.string();
    message += "': ";
    message += std::strerror(error);
    if (error == ENOENT) {
        return common::Status::NotFound(std::move(message));
    }
    if (error == ENOSPC) {
        return common::Status::Error(common::ErrorCode::kNoSpace,
                                     std::move(message), error);
    }
    return common::Status::IOError(std::move(message), error);
}

common::Status FdError(const char* operation, int fd, int error) {
    std::string message{operation};
    message += " on fd ";
    message += std::to_string(fd);
    message += ": ";
    message += std::strerror(error);
    if (error == ENOSPC) {
        return common::Status::Error(common::ErrorCode::kNoSpace,
                                     std::move(message), error);
    }
    return common::Status::IOError(std::move(message), error);
}

bool OffsetInRange(std::uint64_t offset, std::size_t length) noexcept {
    const auto max_offset = static_cast<std::uint64_t>(
        std::numeric_limits<off_t>::max());
    return offset <= max_offset &&
           length <= static_cast<std::size_t>(max_offset - offset);
}

}  // namespace

common::Result<int> PosixIoBackend::OpenFile(const std::filesystem::path& path,
                                             bool create,
                                             bool read_only) {
    int flags = read_only ? O_RDONLY : O_RDWR;
    if (create) {
        flags |= O_CREAT;
    }
    flags |= O_CLOEXEC;

    int fd = -1;
    do {
        fd = ::open(path.c_str(), flags, 0644);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0) {
        return PathError("failed to open file", path, errno);
    }
    return fd;
}

common::Status PosixIoBackend::CloseFile(int fd) {
    if (fd < 0) {
        return common::Status::InvalidArgument("invalid file descriptor");
    }
    const int result = ::close(fd);
    if (result != 0) {
        return FdError("close failed", fd, errno);
    }
    return common::Status::Ok();
}

common::Result<std::size_t> PosixIoBackend::Pread(
    int fd, std::span<std::uint8_t> buffer, std::uint64_t offset) {
    if (fd < 0) {
        return common::Status::InvalidArgument("invalid file descriptor");
    }
    if (buffer.empty()) {
        return std::size_t{0};
    }
    if (!OffsetInRange(offset, buffer.size())) {
        return common::Status::InvalidArgument("pread range overflow");
    }

    std::size_t total = 0;
    while (total < buffer.size()) {
        const auto current_offset = static_cast<off_t>(offset + total);
        const auto remaining = buffer.size() - total;
        ssize_t bytes = -1;
        do {
            bytes = ::pread(fd, buffer.data() + total, remaining,
                            current_offset);
        } while (bytes < 0 && errno == EINTR);

        if (bytes < 0) {
            return FdError("pread failed", fd, errno);
        }
        if (bytes == 0) {
            break;
        }
        total += static_cast<std::size_t>(bytes);
    }
    return total;
}

common::Status PosixIoBackend::Pwrite(int fd,
                                      std::span<const std::uint8_t> data,
                                      std::uint64_t offset) {
    if (fd < 0) {
        return common::Status::InvalidArgument("invalid file descriptor");
    }
    if (data.empty()) {
        return common::Status::Ok();
    }
    if (!OffsetInRange(offset, data.size())) {
        return common::Status::InvalidArgument("pwrite range overflow");
    }

    std::size_t total = 0;
    while (total < data.size()) {
        const auto current_offset = static_cast<off_t>(offset + total);
        const auto remaining = data.size() - total;
        ssize_t bytes = -1;
        do {
            bytes = ::pwrite(fd, data.data() + total, remaining,
                             current_offset);
        } while (bytes < 0 && errno == EINTR);

        if (bytes < 0) {
            return FdError("pwrite failed", fd, errno);
        }
        if (bytes == 0) {
            return FdError("pwrite made no progress", fd, EIO);
        }
        total += static_cast<std::size_t>(bytes);
    }
    return common::Status::Ok();
}

common::Status PosixIoBackend::Truncate(int fd, std::uint64_t size) {
    if (fd < 0) {
        return common::Status::InvalidArgument("invalid file descriptor");
    }
    const auto max_size = static_cast<std::uint64_t>(
        std::numeric_limits<off_t>::max());
    if (size > max_size) {
        return common::Status::InvalidArgument("truncate size overflow");
    }

    int result = -1;
    do {
        result = ::ftruncate(fd, static_cast<off_t>(size));
    } while (result != 0 && errno == EINTR);

    if (result != 0) {
        return FdError("ftruncate failed", fd, errno);
    }
    return common::Status::Ok();
}

common::Status PosixIoBackend::Fdatasync(int fd) {
    if (fd < 0) {
        return common::Status::InvalidArgument("invalid file descriptor");
    }
    int result = -1;
    do {
        result = ::fdatasync(fd);
    } while (result != 0 && errno == EINTR);

    if (result != 0) {
        return FdError("fdatasync failed", fd, errno);
    }
    return common::Status::Ok();
}

common::Status PosixIoBackend::SyncDirectory(
    const std::filesystem::path& path) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0) {
        return PathError("failed to open directory", path, errno);
    }

    int result = -1;
    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);
    const int sync_error = result == 0 ? 0 : errno;

    const int close_result = ::close(fd);
    const int close_error = close_result == 0 ? 0 : errno;

    if (result != 0) {
        return FdError("directory fsync failed", fd, sync_error);
    }
    if (close_result != 0) {
        return FdError("directory close failed", fd, close_error);
    }
    return common::Status::Ok();
}

common::Status PosixIoBackend::Rename(const std::filesystem::path& from,
                                      const std::filesystem::path& to) {
    int result = -1;
    do {
        result = ::rename(from.c_str(), to.c_str());
    } while (result != 0 && errno == EINTR);

    if (result != 0) {
        std::string message{"failed to rename '"};
        message += from.string();
        message += "' to '";
        message += to.string();
        message += "': ";
        message += std::strerror(errno);
        return common::Status::IOError(std::move(message), errno);
    }
    return common::Status::Ok();
}

common::Status PosixIoBackend::Remove(const std::filesystem::path& path) {
    int result = -1;
    do {
        result = ::unlink(path.c_str());
    } while (result != 0 && errno == EINTR);

    if (result != 0 && errno != ENOENT) {
        return PathError("failed to remove file", path, errno);
    }
    return common::Status::Ok();
}

}  // namespace minidb::storage::internal
