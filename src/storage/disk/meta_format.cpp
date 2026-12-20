#include "meta_format.h"

#include "minidb/common/crc32c.h"
#include "minidb/common/endian.h"
#include "minidb/storage/disk_manager.h"

#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace minidb::storage::internal {
namespace {

constexpr std::size_t kFixedHeaderSize = 32;
constexpr std::size_t kFileEntrySize = 8;
constexpr std::size_t kFreePageSize = 8;
constexpr std::size_t kChecksumSize = 4;

common::Status ValidateSnapshot(const MetaSnapshot& snapshot) {
    if (snapshot.next_file_id == 0) {
        return common::Status::InvalidArgument(
            "metadata next_file_id must be non-zero");
    }

    if (snapshot.files.size() >
        std::numeric_limits<std::uint32_t>::max()) {
        return common::Status::InvalidArgument(
            "metadata file count exceeds uint32 limit");
    }
    if (snapshot.free_pages.size() >
        std::numeric_limits<std::uint32_t>::max()) {
        return common::Status::InvalidArgument(
            "metadata free page count exceeds uint32 limit");
    }

    std::unordered_map<std::uint32_t, std::uint32_t> page_counts;
    page_counts.reserve(snapshot.files.size());
    std::uint64_t total_pages = 0;

    for (const auto& file : snapshot.files) {
        if (file.file_id == 0) {
            return common::Status::InvalidArgument(
                "metadata file_id must be non-zero");
        }
        if (file.page_count > kMaxPagesPerFile) {
            return common::Status::InvalidArgument(
                "metadata file page_count exceeds kMaxPagesPerFile");
        }
        if (file.file_id >= snapshot.next_file_id) {
            return common::Status::InvalidArgument(
                "metadata file_id must be below next_file_id");
        }
        if (!page_counts.emplace(file.file_id, file.page_count).second) {
            return common::Status::InvalidArgument(
                "metadata contains duplicate file_id");
        }
        total_pages += file.page_count;
    }

    std::unordered_set<common::PageIdValue> free_ids;
    free_ids.reserve(snapshot.free_pages.size());
    for (const auto& page_id : snapshot.free_pages) {
        if (!page_id.valid()) {
            return common::Status::InvalidArgument(
                "metadata contains invalid free page id");
        }
        const auto it = page_counts.find(page_id.file_id());
        if (it == page_counts.end()) {
            return common::Status::InvalidArgument(
                "metadata free page references unknown file");
        }
        if (page_id.page_no() >= it->second) {
            return common::Status::InvalidArgument(
                "metadata free page is outside its file");
        }
        if (!free_ids.insert(page_id.value).second) {
            return common::Status::InvalidArgument(
                "metadata contains duplicate free page id");
        }
    }

    if (free_ids.size() > total_pages) {
        return common::Status::InvalidArgument(
            "metadata free page count exceeds total pages");
    }
    return common::Status::Ok();
}

bool SizesFit(std::size_t file_count,
              std::size_t free_count,
              std::size_t& total) noexcept {
    if (file_count >
        (std::numeric_limits<std::size_t>::max() - kFixedHeaderSize -
         kChecksumSize) /
            kFileEntrySize) {
        return false;
    }
    const std::size_t after_files =
        kFixedHeaderSize + file_count * kFileEntrySize;
    if (free_count > (std::numeric_limits<std::size_t>::max() -
                      after_files - kChecksumSize) /
                         kFreePageSize) {
        return false;
    }
    total = after_files + free_count * kFreePageSize + kChecksumSize;
    return true;
}

}  // namespace

common::Result<std::vector<std::uint8_t>> MetaCodec::Encode(
    const MetaSnapshot& snapshot) {
    const auto status = ValidateSnapshot(snapshot);
    if (!status.ok()) {
        return status;
    }

    std::size_t total_size = 0;
    if (!SizesFit(snapshot.files.size(), snapshot.free_pages.size(),
                  total_size)) {
        return common::Status::InvalidArgument(
            "metadata snapshot is too large to encode");
    }

    std::vector<std::uint8_t> bytes(total_size, 0);
    auto* cursor = bytes.data();

    common::EncodeLittleEndian(cursor + 0, kMetaMagic);
    common::EncodeLittleEndian(cursor + 4, kMetaFormatVersion);
    common::EncodeLittleEndian(cursor + 6, snapshot.flags);
    common::EncodeLittleEndian(cursor + 8, snapshot.shard_id);
    common::EncodeLittleEndian(cursor + 12, snapshot.next_file_id);
    common::EncodeLittleEndian(cursor + 16, snapshot.generation);
    common::EncodeLittleEndian(
        cursor + 24, static_cast<std::uint32_t>(snapshot.files.size()));
    common::EncodeLittleEndian(
        cursor + 28, static_cast<std::uint32_t>(snapshot.free_pages.size()));

    auto* file_cursor = cursor + kFixedHeaderSize;
    for (const auto& file : snapshot.files) {
        common::EncodeLittleEndian(file_cursor + 0, file.file_id);
        common::EncodeLittleEndian(file_cursor + 4, file.page_count);
        file_cursor += kFileEntrySize;
    }

    for (const auto& page_id : snapshot.free_pages) {
        common::EncodeLittleEndian(file_cursor, page_id.value);
        file_cursor += kFreePageSize;
    }

    const auto crc = common::Crc32cOf(
        std::span<const std::uint8_t>(bytes.data(), bytes.size() - 4));
    common::EncodeLittleEndian(file_cursor, crc);
    return bytes;
}

common::Result<MetaSnapshot> MetaCodec::Decode(
    std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kFixedHeaderSize + kChecksumSize) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     "metadata header is truncated");
    }

    const auto magic = common::DecodeLittleEndian<std::uint32_t>(bytes.data());
    if (magic != kMetaMagic) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     "metadata magic mismatch");
    }
    const auto version =
        common::DecodeLittleEndian<std::uint16_t>(bytes.data() + 4);
    if (version != kMetaFormatVersion) {
        return common::Status::Error(common::ErrorCode::kUnsupportedVersion,
                                     "unsupported metadata format version");
    }

    const auto stored_crc = common::DecodeLittleEndian<std::uint32_t>(
        bytes.data() + bytes.size() - kChecksumSize);
    const auto actual_crc = common::Crc32cOf(
        bytes.first(bytes.size() - kChecksumSize));
    if (stored_crc != actual_crc) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     "metadata checksum mismatch");
    }

    const auto file_count =
        common::DecodeLittleEndian<std::uint32_t>(bytes.data() + 24);
    const auto free_count =
        common::DecodeLittleEndian<std::uint32_t>(bytes.data() + 28);

    std::size_t expected_size = 0;
    if (!SizesFit(static_cast<std::size_t>(file_count),
                  static_cast<std::size_t>(free_count), expected_size) ||
        expected_size != bytes.size()) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     "metadata length does not match counts");
    }

    MetaSnapshot snapshot;
    snapshot.flags = common::DecodeLittleEndian<std::uint16_t>(bytes.data() + 6);
    snapshot.shard_id =
        common::DecodeLittleEndian<std::uint32_t>(bytes.data() + 8);
    snapshot.next_file_id =
        common::DecodeLittleEndian<std::uint32_t>(bytes.data() + 12);
    snapshot.generation =
        common::DecodeLittleEndian<std::uint64_t>(bytes.data() + 16);

    snapshot.files.reserve(file_count);
    const auto* cursor = bytes.data() + kFixedHeaderSize;
    for (std::uint32_t i = 0; i < file_count; ++i) {
        MetaFileEntry entry;
        entry.file_id = common::DecodeLittleEndian<std::uint32_t>(cursor + 0);
        entry.page_count = common::DecodeLittleEndian<std::uint32_t>(cursor + 4);
        snapshot.files.push_back(entry);
        cursor += kFileEntrySize;
    }

    snapshot.free_pages.reserve(free_count);
    for (std::uint32_t i = 0; i < free_count; ++i) {
        snapshot.free_pages.push_back(
            common::PageId{common::DecodeLittleEndian<std::uint64_t>(cursor)});
        cursor += kFreePageSize;
    }

    const auto validation = ValidateSnapshot(snapshot);
    if (!validation.ok()) {
        return common::Status::Error(common::ErrorCode::kPageCorrupted,
                                     std::string(validation.message()));
    }
    return snapshot;
}

}  // namespace minidb::storage::internal
