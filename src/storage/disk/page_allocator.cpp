#include "page_allocator.h"

#include <algorithm>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace minidb::storage::internal {
namespace {

constexpr std::uint32_t kMaxFileId =
    std::numeric_limits<std::uint32_t>::max();

common::Status ValidateState(const PageAllocatorState& state) {
    if (state.next_file_id == 0) {
        return common::Status::InvalidArgument(
            "allocator next_file_id must be non-zero");
    }

    std::unordered_map<std::uint32_t, std::uint32_t> page_counts;
    page_counts.reserve(state.files.size());
    std::uint64_t total_pages = 0;

    for (const auto& file : state.files) {
        if (file.file_id == 0) {
            return common::Status::InvalidArgument(
                "allocator file_id must be non-zero");
        }
        if (file.page_count > kMaxPagesPerFile) {
            return common::Status::InvalidArgument(
                "allocator file page_count exceeds kMaxPagesPerFile");
        }
        if (file.file_id >= state.next_file_id) {
            return common::Status::InvalidArgument(
                "allocator file_id must be below next_file_id");
        }
        if (!page_counts.emplace(file.file_id, file.page_count).second) {
            return common::Status::InvalidArgument(
                "allocator contains duplicate file_id");
        }
        total_pages += file.page_count;
    }

    std::unordered_set<common::PageIdValue> free_ids;
    free_ids.reserve(state.free_pages.size());
    for (const auto& page_id : state.free_pages) {
        if (!page_id.valid()) {
            return common::Status::InvalidArgument(
                "allocator contains invalid free page id");
        }
        const auto it = page_counts.find(page_id.file_id());
        if (it == page_counts.end()) {
            return common::Status::InvalidArgument(
                "allocator free page references unknown file");
        }
        if (page_id.page_no() >= it->second) {
            return common::Status::InvalidArgument(
                "allocator free page is outside its file");
        }
        if (!free_ids.insert(page_id.value).second) {
            return common::Status::InvalidArgument(
                "allocator contains duplicate free page id");
        }
    }
    if (free_ids.size() > total_pages) {
        return common::Status::InvalidArgument(
            "allocator free page count exceeds total pages");
    }
    return common::Status::Ok();
}

void SortFiles(PageAllocatorState& state) {
    std::sort(state.files.begin(), state.files.end(),
              [](const FileAllocationInfo& lhs,
                 const FileAllocationInfo& rhs) {
                  return lhs.file_id < rhs.file_id;
              });
}

}  // namespace

struct PageAllocator::Impl {
    PageAllocatorState state;
};

PageAllocator::PageAllocator() : _impl(std::make_unique<Impl>()) {}

PageAllocator::~PageAllocator() = default;

common::Result<common::PageId> PageAllocator::Allocate() {
    auto& state = _impl->state;
    if (!state.free_pages.empty()) {
        const auto page_id = state.free_pages.back();
        state.free_pages.pop_back();
        return page_id;
    }

    if (!state.files.empty() &&
        state.files.back().page_count < kMaxPagesPerFile) {
        auto& file = state.files.back();
        const auto page_id =
            common::PageId::Make(file.file_id, file.page_count);
        ++file.page_count;
        return page_id;
    }

    if (state.next_file_id == kMaxFileId) {
        return common::Status::Error(
            common::ErrorCode::kResourceExhausted,
            "allocator exhausted available data file ids");
    }

    const std::uint32_t file_id = state.next_file_id;
    const auto page_id = common::PageId::Make(file_id, 0);
    state.files.push_back(FileAllocationInfo{file_id, 1});
    ++state.next_file_id;
    return page_id;
}

common::Status PageAllocator::Free(common::PageId id) {
    if (!id.valid()) {
        return common::Status::InvalidArgument(
            "cannot free invalid page id");
    }

    FileAllocationInfo* target = nullptr;
    for (auto& file : _impl->state.files) {
        if (file.file_id == id.file_id()) {
            target = &file;
            break;
        }
    }
    if (target == nullptr || id.page_no() >= target->page_count) {
        return common::Status::InvalidArgument(
            "cannot free page that does not belong to an allocated file");
    }

    const auto& free_pages = _impl->state.free_pages;
    if (std::find(free_pages.begin(), free_pages.end(), id) !=
        free_pages.end()) {
        return common::Status::InvalidArgument(
            "page is already on the free list");
    }
    _impl->state.free_pages.push_back(id);
    return common::Status::Ok();
}

common::Status PageAllocator::ClaimForRecovery(common::PageId id) {
    if (!id.valid() || id.file_id() == 0) {
        return common::Status::InvalidArgument(
            "cannot claim invalid page id");
    }
    if (id.page_no() >= kMaxPagesPerFile) {
        return common::Status::InvalidArgument(
            "cannot claim page beyond per-file page limit");
    }

    auto& state = _impl->state;
    FileAllocationInfo* target = nullptr;
    for (auto& file : state.files) {
        if (file.file_id == id.file_id()) {
            target = &file;
            break;
        }
    }

    if (target == nullptr) {
        if (id.file_id() == kMaxFileId) {
            return common::Status::Error(
                common::ErrorCode::kResourceExhausted,
                "cannot represent file id after claimed page");
        }
        if (id.file_id() >= state.next_file_id) {
            state.next_file_id = id.file_id() + 1;
        }
        state.files.push_back(
            FileAllocationInfo{id.file_id(), id.page_no() + 1});
        SortFiles(state);
    } else if (id.page_no() >= target->page_count) {
        target->page_count = id.page_no() + 1;
    }

    auto& free_pages = state.free_pages;
    free_pages.erase(std::remove(free_pages.begin(), free_pages.end(), id),
                     free_pages.end());
    return common::Status::Ok();
}

common::Status PageAllocator::ValidateAllocated(common::PageId id,
                                               bool reject_free) const {
    if (!id.valid()) {
        return common::Status::InvalidArgument("invalid page id");
    }
    if (id.file_id() == 0) {
        return common::Status::InvalidArgument(
            "page id has zero file_id");
    }
    if (id.page_no() >= kMaxPagesPerFile) {
        return common::Status::InvalidArgument(
            "page number exceeds per-file page limit");
    }

    const FileAllocationInfo* target = nullptr;
    for (const auto& file : _impl->state.files) {
        if (file.file_id == id.file_id()) {
            target = &file;
            break;
        }
    }
    if (target == nullptr) {
        return common::Status::InvalidArgument(
            "page id references unknown data file");
    }
    if (id.page_no() >= target->page_count) {
        return common::Status::InvalidArgument(
            "page id is beyond allocated file range");
    }
    if (reject_free) {
        const auto& free_pages = _impl->state.free_pages;
        if (std::find(free_pages.begin(), free_pages.end(), id) !=
            free_pages.end()) {
            return common::Status::InvalidArgument(
                "page id is on the free list");
        }
    }
    return common::Status::Ok();
}

common::Result<PageAllocatorState> PageAllocator::Snapshot() const {
    return _impl->state;
}

common::Status PageAllocator::Restore(PageAllocatorState state) {
    const auto status = ValidateState(state);
    if (!status.ok()) {
        return status;
    }
    SortFiles(state);
    _impl->state = std::move(state);
    return common::Status::Ok();
}

common::Result<PageIdStats> PageAllocator::Stats() const {
    if (_impl->state.files.size() >
        std::numeric_limits<std::uint32_t>::max()) {
        return common::Status::Error(
            common::ErrorCode::kResourceExhausted,
            "allocator file count exceeds stats limit");
    }
    PageIdStats stats;
    stats.file_count = static_cast<std::uint32_t>(_impl->state.files.size());
    std::uint64_t total_pages = 0;
    for (const auto& file : _impl->state.files) {
        total_pages += file.page_count;
    }
    stats.total_pages = total_pages;
    stats.free_pages =
        static_cast<std::uint64_t>(_impl->state.free_pages.size());
    stats.allocated_pages = total_pages - stats.free_pages;
    stats.data_bytes = total_pages * static_cast<std::uint64_t>(kDiskPageSize);
    return stats;
}

}  // namespace minidb::storage::internal
