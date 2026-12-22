#pragma once

#include "minidb/common/result.h"
#include "minidb/common/status.h"
#include "minidb/common/types.h"
#include "minidb/storage/clock_replacer.h"
#include "minidb/storage/disk_manager.h"
#include "minidb/storage/page.h"
#include "minidb/storage/page_guard.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace minidb::storage {

// Invoked before writing a dirty page so the WAL is durable up to page_lsn
// (WAL-before-data). Must return an error if the WAL cannot be flushed.
using WalFlushCallback = std::function<common::Status(common::LSN)>;

struct BufferPoolStats {
    std::size_t num_frames{0};
    std::size_t resident_pages{0};
    std::size_t free_frames{0};
    std::size_t pinned_frames{0};
    std::size_t dirty_frames{0};
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
    std::uint64_t evictions{0};
    std::uint64_t pages_flushed{0};
    std::uint64_t pages_created{0};
    std::uint64_t io_errors{0};
    std::uint64_t wal_flush_failures{0};
};

// Thread-safe page cache for a single shard.
// Lifecycle: DiskManager must outlive BufferPoolManager, which must outlive
// every PageGuard it produced.
class BufferPoolManager {
public:
    BufferPoolManager(std::size_t num_frames, DiskManager* disk,
                      WalFlushCallback wal_flush = {});
    ~BufferPoolManager() = default;

    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;
    BufferPoolManager(BufferPoolManager&&) = delete;
    BufferPoolManager& operator=(BufferPoolManager&&) = delete;

    // Returns a pinned, latched page. Concurrent fetches of the same page
    // are coalesced into a single disk read.
    common::Result<PageGuard> FetchPage(
        common::PageId id,
        PageLatchMode mode = PageLatchMode::kShared);

    // Allocates a page on disk and returns it pinned in the buffer pool.
    // The frame is marked dirty and initialized as a data page.
    common::Result<PageGuard> NewPage(
        common::PageId* out_id,
        PageLatchMode mode = PageLatchMode::kExclusive);

    // Writes back a dirty resident page and waits for completion.
    // Returns Ok if the page is not resident (already on disk).
    common::Status FlushPage(common::PageId id);

    // Writes back all currently dirty resident pages.
    common::Status FlushAll();

    // Evicts one unpinned page and returns its PageId.
    // If flush_dirty is false, dirty victims are skipped; if true they are
    // written back before eviction.
    common::Result<common::PageId> EvictOne(bool flush_dirty);

    BufferPoolStats Stats() const;

    bool IsResident(common::PageId id) const;

private:
    struct Frame {
        Page page;
        common::PageId page_id{};
        std::uint32_t pin_count{0};
        bool dirty{false};
        bool loading{false};
        std::shared_mutex latch;
    };

    friend class PageGuard;

    bool Configured() const noexcept { return _valid; }
    static bool ValidatePageId(common::PageId id) noexcept {
        return id.valid();
    }

    bool SelectVictimLocked(bool allow_dirty,
                            common::FrameId& out_frame) noexcept;
    bool ReserveFrameForLoadLocked(common::PageId new_id,
                                   common::FrameId& out_frame,
                                   common::PageId& old_id,
                                   bool& old_dirty);
    common::Status WriteBackPage(common::PageId id, const Page& page);

    Page* PageForFrame(common::FrameId frame) noexcept;
    void MarkFrameDirty(common::FrameId frame);
    void UnlockFrameLatch(common::FrameId frame, PageLatchMode mode) noexcept;
    void UnpinFrame(common::FrameId frame);

    std::vector<std::unique_ptr<Frame>> _frames;
    std::unordered_map<common::PageId, common::FrameId> _page_table;
    std::vector<common::FrameId> _free_list;
    ClockReplacer _replacer;
    mutable std::mutex _table_mutex;
    std::condition_variable _load_cv;
    DiskManager* _disk{nullptr};
    WalFlushCallback _wal_flush;
    bool _valid{false};

    std::uint64_t _cache_hits{0};
    std::uint64_t _cache_misses{0};
    std::uint64_t _evictions{0};
    std::uint64_t _pages_flushed{0};
    std::uint64_t _pages_created{0};
    std::uint64_t _io_errors{0};
    std::uint64_t _wal_flush_failures{0};
};

}  // namespace minidb::storage
