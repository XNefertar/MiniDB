#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"
#include "minidb/common/types.h"
#include "minidb/storage/buffer_pool_manager.h"
#include "minidb/storage/page_guard.h"
#include "minidb/storage/record.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace minidb::storage {

// Slot 0 of every TableHeap data page holds an 8-byte little-endian link to
// the next page in the heap chain (0 marks the tail). User tuples start at
// slot 1, so RIDs returned by TableHeap never use this slot.
inline constexpr std::uint32_t kTablePageLinkSlotId = 0;

// Forward iterator over a TableHeap page chain.
// Holds a shared latch/pin on the current page while iterating; the buffer
// pool manager must outlive the iterator.
class TableIterator {
public:
    TableIterator() = default;
    TableIterator(TableIterator&&) noexcept = default;
    TableIterator& operator=(TableIterator&&) noexcept = default;
    TableIterator(const TableIterator&) = delete;
    TableIterator& operator=(const TableIterator&) = delete;

    // Returns the next live tuple and its RID, nullopt when exhausted, or an
    // error if a page/link is unreadable or corrupted.
    common::Result<std::optional<std::pair<Tuple, common::RID>>> Next();

    bool Valid() const noexcept { return _bpm != nullptr && !_done; }

private:
    friend class TableHeap;

    TableIterator(BufferPoolManager* bpm, common::PageId first_page_id);

    BufferPoolManager* _bpm{nullptr};
    common::PageId _next_page_id{};
    common::PageId _current_page_id{};
    std::uint32_t _next_slot{1};
    PageGuard _guard;
    bool _done{true};
};

// Stores tuple versions in a singly linked chain of SlottedPages.
// Thread-safe: mutations are serialized by an internal mutex; reads fetch
// pages with shared latches and copy tuple bytes out.
class TableHeap {
public:
    TableHeap(BufferPoolManager* bpm, common::PageId first_page_id);

    TableHeap(const TableHeap&) = delete;
    TableHeap& operator=(const TableHeap&) = delete;
    TableHeap(TableHeap&&) = delete;
    TableHeap& operator=(TableHeap&&) = delete;

    common::PageId FirstPageId() const;

    common::Result<common::RID> InsertTuple(const Tuple& tuple);
    common::Result<std::optional<Tuple>> GetTuple(common::RID rid) const;

    // In-place record replacement. MVCC updates insert a new version record
    // instead of calling UpdateTuple.
    common::Status UpdateTuple(common::RID rid, const Tuple& tuple);

    common::Status DeleteTuple(common::RID rid);

    common::Result<TableIterator> BeginScan() const;

    static constexpr std::size_t kPageLinkSize = sizeof(common::PageIdValue);

private:
    common::Status ResolveTailLocked();
    common::Result<common::PageId> AllocateDataPageLocked();

    BufferPoolManager* _bpm{nullptr};
    mutable std::mutex _mutex;
    common::PageId _first_page_id{};
    common::PageId _last_page_id{};
};

}  // namespace minidb::storage
