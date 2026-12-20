#include "meta_store.h"

#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace minidb::storage::internal {
namespace {

constexpr std::size_t kReadChunkSize = 64 * 1024;
constexpr std::size_t kSlotCount = 2;

const char* const kSlotNames[kSlotCount] = {"meta.a", "meta.b"};

std::filesystem::path SlotPath(const std::filesystem::path& data_dir,
                               std::size_t slot) {
    return data_dir / kSlotNames[slot];
}

common::Result<std::vector<std::uint8_t>> ReadAll(IoBackend* io, int fd) {
    std::vector<std::uint8_t> content;
    std::uint64_t offset = 0;
    for (;;) {
        std::array<std::uint8_t, kReadChunkSize> chunk{};
        auto read_result =
            io->Pread(fd, std::span<std::uint8_t>(chunk), offset);
        if (!read_result.ok()) {
            return read_result.status();
        }
        const auto count = read_result.value();
        content.insert(content.end(), chunk.begin(),
                       chunk.begin() + static_cast<std::ptrdiff_t>(count));
        offset += count;
        if (count < chunk.size()) {
            break;
        }
    }
    return content;
}

struct SlotReadResult {
    bool exists{false};
    std::optional<MetaSnapshot> snapshot;
    common::Status error;
};

SlotReadResult ReadSlot(IoBackend* io,
                        const std::filesystem::path& path) {
    SlotReadResult result;
    auto open_result = io->OpenFile(path, /*create=*/false,
                                    /*read_only=*/true);
    if (!open_result.ok()) {
        if (open_result.status().code() == common::ErrorCode::kNotFound) {
            return result;
        }
        result.error = open_result.status();
        return result;
    }

    result.exists = true;
    const int fd = open_result.value();
    auto bytes_result = ReadAll(io, fd);
    const auto close_status = io->CloseFile(fd);
    if (!bytes_result.ok()) {
        result.error = bytes_result.status();
        return result;
    }
    if (!close_status.ok()) {
        result.error = close_status;
        return result;
    }

    auto decoded = MetaCodec::Decode(bytes_result.value());
    if (!decoded.ok()) {
        result.error = decoded.status();
        return result;
    }
    result.snapshot = std::move(decoded).value();
    return result;
}

struct SlotSelection {
    std::size_t target_slot{0};
};

SlotSelection SelectWritableSlot(const std::filesystem::path& data_dir,
                                 IoBackend* io) {
    bool valid[kSlotCount] = {false, false};
    std::uint64_t generation[kSlotCount] = {0, 0};

    for (std::size_t slot = 0; slot < kSlotCount; ++slot) {
        auto loaded = ReadSlot(io, SlotPath(data_dir, slot));
        if (loaded.snapshot.has_value()) {
            valid[slot] = true;
            generation[slot] = loaded.snapshot->generation;
        }
    }

    if (valid[0] && valid[1]) {
        return SlotSelection{generation[0] <= generation[1] ? 0u : 1u};
    }
    if (valid[0]) {
        return SlotSelection{1};
    }
    if (valid[1]) {
        return SlotSelection{0};
    }
    return SlotSelection{0};
}

}  // namespace

struct MetaStore::Impl {
    Impl(std::filesystem::path dir, IoBackend* backend)
        : data_dir(std::move(dir)), io(backend) {}

    std::filesystem::path data_dir;
    IoBackend* io;
};

MetaStore::MetaStore(std::filesystem::path data_dir, IoBackend* io)
    : _impl(std::make_unique<Impl>(std::move(data_dir), io)) {}

MetaStore::~MetaStore() = default;

common::Result<MetaSnapshot> MetaStore::Load() const {
    SlotReadResult slots[kSlotCount];
    const auto& data_dir = _impl->data_dir;
    for (std::size_t slot = 0; slot < kSlotCount; ++slot) {
        slots[slot] = ReadSlot(_impl->io, SlotPath(data_dir, slot));
        if (slots[slot].error.ok() && slots[slot].snapshot.has_value()) {
            continue;
        }
        if (!slots[slot].error.ok() &&
            slots[slot].error.code() != common::ErrorCode::kPageCorrupted &&
            slots[slot].error.code() !=
                common::ErrorCode::kUnsupportedVersion) {
            return slots[slot].error;
        }
        if (slots[slot].exists && slots[slot].snapshot.has_value() == false &&
            slots[slot].error.ok()) {
            slots[slot].error = common::Status::Error(
                common::ErrorCode::kPageCorrupted,
                "metadata slot is empty");
        }
    }

    const bool any_valid =
        slots[0].snapshot.has_value() || slots[1].snapshot.has_value();
    if (!any_valid) {
        if (slots[0].error.ok() && slots[1].error.ok()) {
            return common::Status::NotFound("metadata files not found");
        }
        if (slots[0].error.ok()) {
            return slots[1].error;
        }
        if (slots[1].error.ok()) {
            return slots[0].error;
        }
        return slots[0].error;
    }

    const MetaSnapshot* best = nullptr;
    if (slots[0].snapshot.has_value()) {
        best = &*slots[0].snapshot;
    }
    if (slots[1].snapshot.has_value() &&
        (best == nullptr || slots[1].snapshot->generation > best->generation)) {
        best = &*slots[1].snapshot;
    }
    return *best;
}

common::Status MetaStore::Persist(const MetaSnapshot& snapshot) {
    auto encoded = MetaCodec::Encode(snapshot);
    if (!encoded.ok()) {
        return encoded.status();
    }
    const auto& bytes = encoded.value();

    const auto target_slot = SelectWritableSlot(_impl->data_dir, _impl->io);
    const auto slot_path = SlotPath(_impl->data_dir, target_slot.target_slot);
    auto temp_path = slot_path;
    temp_path += ".tmp";

    const auto remove_status = _impl->io->Remove(temp_path);
    if (!remove_status.ok()) {
        return remove_status;
    }

    auto open_result = _impl->io->OpenFile(temp_path, /*create=*/true,
                                           /*read_only=*/false);
    if (!open_result.ok()) {
        return open_result.status();
    }
    const int fd = open_result.value();

    common::Status status = _impl->io->Pwrite(fd, bytes, 0);
    if (status.ok()) {
        status = _impl->io->Fdatasync(fd);
    }
    const auto close_status = _impl->io->CloseFile(fd);
    if (status.ok() && !close_status.ok()) {
        status = close_status;
    }

    if (!status.ok()) {
        (void)_impl->io->Remove(temp_path);
        return status;
    }

    status = _impl->io->Rename(temp_path, slot_path);
    if (!status.ok()) {
        (void)_impl->io->Remove(temp_path);
        return status;
    }
    return _impl->io->SyncDirectory(_impl->data_dir);
}

}  // namespace minidb::storage::internal
