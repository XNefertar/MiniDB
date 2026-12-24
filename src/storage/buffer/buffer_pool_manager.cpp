#include "minidb/storage/buffer_pool_manager.h"

#include <limits>
#include <utility>

namespace minidb::storage {

BufferPoolManager::BufferPoolManager(std::size_t num_frames, DiskManager* disk,
                                     WalFlushCallback wal_flush)
    : _replacer(num_frames),
      _disk(disk),
      _wal_flush(std::move(wal_flush)) {
    constexpr std::size_t kMaxFrames =
        std::numeric_limits<common::FrameId>::max();
    if (_disk == nullptr || num_frames == 0 || num_frames > kMaxFrames) {
        _valid = false;
        return;
    }
    _frames.reserve(num_frames);
    _free_list.reserve(num_frames);
    for (std::size_t i = 0; i < num_frames; ++i) {
        _frames.push_back(std::make_unique<Frame>());
        _free_list.push_back(static_cast<common::FrameId>(i));
    }
    _valid = true;
}

bool BufferPoolManager::SelectVictimLocked(
    bool allow_dirty, common::FrameId& out_frame) {
    std::vector<common::FrameId> skipped_dirty;
    auto restore_skipped = [&]() {
        for (const common::FrameId id : skipped_dirty) {
            _replacer.Unpin(id);
        }
    };

    for (std::size_t attempt = 0; attempt < _frames.size(); ++attempt) {
        common::FrameId frame_id = common::kInvalidFrameId;
        if (!_replacer.Victim(&frame_id)) {
            break;
        }
        Frame& frame = *_frames[frame_id];
        if (frame.pin_count != 0 || frame.loading) {
            continue;
        }
        if (!allow_dirty && frame.dirty) {
            // Keep the dirty frame out of the candidate set while searching so
            // it cannot be selected again in this call.
            skipped_dirty.push_back(frame_id);
            continue;
        }
        out_frame = frame_id;
        restore_skipped();
        return true;
    }
    restore_skipped();
    return false;
}

bool BufferPoolManager::ReserveFrameForLoadLocked(
    common::PageId new_id, common::FrameId& out_frame,
    common::PageId& old_id, bool& old_dirty) {
    out_frame = common::kInvalidFrameId;
    old_id = common::PageId{};
    old_dirty = false;

    if (!_free_list.empty()) {
        out_frame = _free_list.back();
        _free_list.pop_back();
        Frame& frame = *_frames[out_frame];
        frame.loading = true;
        frame.pin_count = 1;
        frame.dirty = false;
        frame.page_id = common::PageId{};
        _page_table[new_id] = out_frame;
        return true;
    }

    common::FrameId victim = common::kInvalidFrameId;
    if (!SelectVictimLocked(/*allow_dirty=*/true, victim)) {
        return false;
    }
    Frame& frame = *_frames[victim];
    old_id = frame.page_id;
    old_dirty = frame.dirty;
    frame.loading = true;
    frame.pin_count = 1;
    out_frame = victim;
    _page_table[new_id] = out_frame;
    return true;
}

common::Status BufferPoolManager::WriteBackPage(common::PageId id,
                                                const Page& page) {
    if (_wal_flush && page.PageLsn() > 0) {
        const common::Status status = _wal_flush(page.PageLsn());
        if (!status.ok()) {
            std::lock_guard<std::mutex> lock(_table_mutex);
            ++_wal_flush_failures;
            return status;
        }
    }
    Page snapshot = page;
    snapshot.ClearDirty();
    snapshot.UpdateChecksum();
    const common::Status status = _disk->WritePage(id, snapshot);
    if (!status.ok()) {
        std::lock_guard<std::mutex> lock(_table_mutex);
        ++_io_errors;
    }
    return status;
}

common::Result<PageGuard> BufferPoolManager::FetchPage(
    common::PageId id, PageLatchMode mode) {
    if (!Configured()) {
        return common::Status::InvalidArgument(
            "buffer pool manager is not configured");
    }
    if (!ValidatePageId(id)) {
        return common::Status::InvalidArgument("page id must be valid");
    }

    for (;;) {
        common::FrameId frame_id = common::kInvalidFrameId;
        bool do_load = false;
        common::PageId victim_id{};
        bool victim_was_dirty = false;

        {
            std::unique_lock<std::mutex> lock(_table_mutex);
            auto it = _page_table.find(id);
            if (it != _page_table.end()) {
                frame_id = it->second;
                Frame& frame = *_frames[frame_id];
                if (frame.loading) {
                    _load_cv.wait(lock);
                    continue;
                }
                ++frame.pin_count;
                _replacer.Pin(frame_id);
                _replacer.SetReferenced(frame_id);
                ++_cache_hits;
            } else {
                if (!ReserveFrameForLoadLocked(id, frame_id, victim_id,
                                               victim_was_dirty)) {
                    return common::Status::Error(
                        common::ErrorCode::kBufferPoolExhausted,
                        "all buffer pool frames are pinned");
                }
                do_load = true;
                ++_cache_misses;
            }
        }

        if (do_load) {
            Frame& frame = *_frames[frame_id];
            common::Status status = common::Status::Ok();
            bool victim_flushed = false;

            if (victim_id.valid() && victim_was_dirty) {
                status = WriteBackPage(victim_id, frame.page);
                if (status.ok()) {
                    victim_flushed = true;
                    frame.page.ClearDirty();
                    frame.page.UpdateChecksum();
                    std::lock_guard<std::mutex> lock(_table_mutex);
                    frame.dirty = false;
                    ++_pages_flushed;
                }
            }

            Page loaded_page;
            if (status.ok()) {
                auto read_result = _disk->ReadPage(id);
                if (!read_result.ok()) {
                    status = read_result.status();
                    std::lock_guard<std::mutex> lock(_table_mutex);
                    ++_io_errors;
                } else {
                    loaded_page = std::move(read_result).value();
                    if (loaded_page.IsDirty()) {
                        loaded_page.ClearDirty();
                        loaded_page.UpdateChecksum();
                    }
                }
            }

            bool install_failed = false;
            {
                std::lock_guard<std::mutex> lock(_table_mutex);
                Frame& locked_frame = *_frames[frame_id];
                if (status.ok()) {
                    if (victim_id.valid()) {
                        auto old_it = _page_table.find(victim_id);
                        if (old_it != _page_table.end() &&
                            old_it->second == frame_id) {
                            _page_table.erase(old_it);
                        }
                    }
                    locked_frame.page = std::move(loaded_page);
                    locked_frame.page_id = id;
                    locked_frame.dirty = false;
                    locked_frame.loading = false;
                    locked_frame.pin_count = 1;
                    _replacer.SetReferenced(frame_id);
                    if (victim_id.valid()) {
                        ++_evictions;
                    }
                    _load_cv.notify_all();
                } else {
                    install_failed = true;
                    auto new_it = _page_table.find(id);
                    if (new_it != _page_table.end() &&
                        new_it->second == frame_id) {
                        _page_table.erase(new_it);
                    }
                    if (victim_id.valid()) {
                        _page_table[victim_id] = frame_id;
                        locked_frame.page_id = victim_id;
                        locked_frame.dirty =
                            victim_was_dirty && !victim_flushed;
                    } else {
                        locked_frame.page_id = common::PageId{};
                        locked_frame.page = Page{};
                        locked_frame.dirty = false;
                        _free_list.push_back(frame_id);
                    }
                    locked_frame.loading = false;
                    locked_frame.pin_count = 0;
                    if (victim_id.valid()) {
                        _replacer.Unpin(frame_id);
                    }
                    _load_cv.notify_all();
                }
            }
            if (install_failed) {
                return status;
            }
        }

        Frame& frame = *_frames[frame_id];
        if (mode == PageLatchMode::kShared) {
            frame.latch.lock_shared();
        } else if (mode == PageLatchMode::kExclusive) {
            frame.latch.lock();
        }
        return PageGuard(this, frame_id, mode);
    }
}

common::Result<PageGuard> BufferPoolManager::NewPage(
    common::PageId* out_id, PageLatchMode mode) {
    if (!Configured()) {
        return common::Status::InvalidArgument(
            "buffer pool manager is not configured");
    }
    if (out_id == nullptr) {
        return common::Status::InvalidArgument(
            "NewPage requires a non-null output page id");
    }

    auto alloc_result = _disk->AllocatePage();
    if (!alloc_result.ok()) {
        return alloc_result.status();
    }
    const common::PageId new_id = alloc_result.value();
    if (!new_id.valid()) {
        return common::Status::Error(common::ErrorCode::kIOError,
                                     "disk manager returned invalid page id");
    }

    common::FrameId frame_id = common::kInvalidFrameId;
    common::PageId victim_id{};
    bool victim_was_dirty = false;
    bool reserved = false;
    {
        std::lock_guard<std::mutex> lock(_table_mutex);
        reserved = ReserveFrameForLoadLocked(new_id, frame_id, victim_id,
                                            victim_was_dirty);
    }
    if (!reserved) {
        (void)_disk->FreePage(new_id);
        return common::Status::Error(common::ErrorCode::kBufferPoolExhausted,
                                     "all buffer pool frames are pinned");
    }

    Frame& frame = *_frames[frame_id];
    common::Status status = common::Status::Ok();
    bool victim_flushed = false;
    if (victim_id.valid() && victim_was_dirty) {
        status = WriteBackPage(victim_id, frame.page);
        if (status.ok()) {
            victim_flushed = true;
            frame.page.ClearDirty();
            frame.page.UpdateChecksum();
        }
    }
    if (!status.ok()) {
        {
            std::lock_guard<std::mutex> lock(_table_mutex);
            auto new_it = _page_table.find(new_id);
            if (new_it != _page_table.end() &&
                new_it->second == frame_id) {
                _page_table.erase(new_it);
            }
            Frame& locked_frame = *_frames[frame_id];
            if (victim_id.valid()) {
                _page_table[victim_id] = frame_id;
                locked_frame.page_id = victim_id;
                locked_frame.dirty = true;
                locked_frame.loading = false;
                locked_frame.pin_count = 0;
                _replacer.Unpin(frame_id);
            } else {
                locked_frame.page_id = common::PageId{};
                locked_frame.page = Page{};
                locked_frame.dirty = false;
                locked_frame.loading = false;
                locked_frame.pin_count = 0;
                _free_list.push_back(frame_id);
            }
            _load_cv.notify_all();
        }
        (void)_disk->FreePage(new_id);
        return status;
    }

    Page page;
    page.Init(PageType::kData, new_id);
    {
        std::lock_guard<std::mutex> lock(_table_mutex);
        if (victim_id.valid()) {
            auto old_it = _page_table.find(victim_id);
            if (old_it != _page_table.end() &&
                old_it->second == frame_id) {
                _page_table.erase(old_it);
            }
        }
        frame.page = std::move(page);
        frame.page_id = new_id;
        frame.dirty = true;
        frame.loading = false;
        frame.pin_count = 1;
        _replacer.SetReferenced(frame_id);
        ++_pages_created;
        if (victim_id.valid()) {
            ++_evictions;
        }
        if (victim_flushed) {
            ++_pages_flushed;
        }
        _load_cv.notify_all();
    }

    *out_id = new_id;
    if (mode == PageLatchMode::kShared) {
        frame.latch.lock_shared();
    } else if (mode == PageLatchMode::kExclusive) {
        frame.latch.lock();
    }
    return PageGuard(this, frame_id, mode);
}

common::Status BufferPoolManager::FlushPage(common::PageId id) {
    if (!Configured()) {
        return common::Status::InvalidArgument(
            "buffer pool manager is not configured");
    }
    if (!ValidatePageId(id)) {
        return common::Status::InvalidArgument("page id must be valid");
    }

    common::FrameId frame_id = common::kInvalidFrameId;
    for (;;) {
        std::unique_lock<std::mutex> lock(_table_mutex);
        auto it = _page_table.find(id);
        if (it == _page_table.end()) {
            return common::Status::Ok();
        }
        frame_id = it->second;
        Frame& frame = *_frames[frame_id];
        if (frame.loading) {
            _load_cv.wait(lock);
            continue;
        }
        ++frame.pin_count;
        _replacer.Pin(frame_id);
        break;
    }

    Frame& frame = *_frames[frame_id];
    frame.latch.lock();

    bool dirty = false;
    {
        std::lock_guard<std::mutex> lock(_table_mutex);
        dirty = frame.dirty;
    }

    common::Status status = common::Status::Ok();
    if (dirty) {
        status = WriteBackPage(id, frame.page);
        if (status.ok()) {
            frame.page.ClearDirty();
            frame.page.UpdateChecksum();
            std::lock_guard<std::mutex> lock(_table_mutex);
            frame.dirty = false;
            ++_pages_flushed;
        }
    }

    frame.latch.unlock();
    UnpinFrame(frame_id);
    return status;
}

common::Status BufferPoolManager::FlushAll() {
    if (!Configured()) {
        return common::Status::InvalidArgument(
            "buffer pool manager is not configured");
    }

    std::vector<common::PageId> dirty_ids;
    {
        std::lock_guard<std::mutex> lock(_table_mutex);
        dirty_ids.reserve(_frames.size());
        for (const auto& frame_ptr : _frames) {
            const Frame& frame = *frame_ptr;
            if (frame.page_id.valid() && frame.dirty && !frame.loading) {
                dirty_ids.push_back(frame.page_id);
            }
        }
    }

    for (const common::PageId id : dirty_ids) {
        const common::Status status = FlushPage(id);
        if (!status.ok()) {
            return status;
        }
    }
    return common::Status::Ok();
}

common::Result<common::PageId> BufferPoolManager::EvictOne(bool flush_dirty) {
    if (!Configured()) {
        return common::Status::InvalidArgument(
            "buffer pool manager is not configured");
    }

    common::FrameId frame_id = common::kInvalidFrameId;
    common::PageId victim_id{};
    bool victim_dirty = false;
    {
        std::lock_guard<std::mutex> lock(_table_mutex);
        if (!SelectVictimLocked(/*allow_dirty=*/flush_dirty, frame_id)) {
            return common::Status::Error(
                common::ErrorCode::kBufferPoolExhausted,
                "no evictable page in buffer pool");
        }
        Frame& frame = *_frames[frame_id];
        victim_id = frame.page_id;
        victim_dirty = frame.dirty;
        frame.loading = true;
        frame.pin_count = 1;
    }

    Frame& frame = *_frames[frame_id];
    bool victim_flushed = false;
    if (victim_dirty) {
        const common::Status status = WriteBackPage(victim_id, frame.page);
        if (!status.ok()) {
            std::lock_guard<std::mutex> lock(_table_mutex);
            frame.loading = false;
            frame.pin_count = 0;
            frame.dirty = true;
            _replacer.Unpin(frame_id);
            _load_cv.notify_all();
            return status;
        }
        victim_flushed = true;
        frame.page.ClearDirty();
        frame.page.UpdateChecksum();
    }

    {
        std::lock_guard<std::mutex> lock(_table_mutex);
        auto it = _page_table.find(victim_id);
        if (it != _page_table.end() && it->second == frame_id) {
            _page_table.erase(it);
        }
        frame.page_id = common::PageId{};
        frame.page = Page{};
        frame.dirty = false;
        frame.loading = false;
        frame.pin_count = 0;
        _free_list.push_back(frame_id);
        ++_evictions;
        if (victim_flushed) {
            ++_pages_flushed;
        }
        _load_cv.notify_all();
    }
    return victim_id;
}

BufferPoolStats BufferPoolManager::Stats() const {
    BufferPoolStats stats;
    std::lock_guard<std::mutex> lock(_table_mutex);
    stats.num_frames = _frames.size();
    for (const auto& frame_ptr : _frames) {
        const Frame& frame = *frame_ptr;
        if (!frame.loading) {
            if (frame.page_id.valid()) {
                ++stats.resident_pages;
            } else {
                ++stats.free_frames;
            }
        }
        if (frame.pin_count > 0) {
            ++stats.pinned_frames;
        }
        if (frame.dirty) {
            ++stats.dirty_frames;
        }
    }
    stats.cache_hits = _cache_hits;
    stats.cache_misses = _cache_misses;
    stats.evictions = _evictions;
    stats.pages_flushed = _pages_flushed;
    stats.pages_created = _pages_created;
    stats.io_errors = _io_errors;
    stats.wal_flush_failures = _wal_flush_failures;
    return stats;
}

bool BufferPoolManager::IsResident(common::PageId id) const {
    std::lock_guard<std::mutex> lock(_table_mutex);
    auto it = _page_table.find(id);
    if (it == _page_table.end()) {
        return false;
    }
    const Frame& frame = *_frames[it->second];
    return !frame.loading;
}

Page* BufferPoolManager::PageForFrame(common::FrameId frame) noexcept {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= _frames.size()) {
        return nullptr;
    }
    return &_frames[frame]->page;
}

void BufferPoolManager::MarkFrameDirty(common::FrameId frame) {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= _frames.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(_table_mutex);
    _frames[frame]->dirty = true;
}

void BufferPoolManager::UnlockFrameLatch(common::FrameId frame,
                                         PageLatchMode mode) noexcept {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= _frames.size()) {
        return;
    }
    if (mode == PageLatchMode::kShared) {
        _frames[frame]->latch.unlock_shared();
    } else if (mode == PageLatchMode::kExclusive) {
        _frames[frame]->latch.unlock();
    }
}

void BufferPoolManager::UnpinFrame(common::FrameId frame) {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= _frames.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(_table_mutex);
    Frame& f = *_frames[frame];
    if (f.pin_count > 0) {
        --f.pin_count;
    }
    if (f.pin_count == 0 && !f.loading && f.page_id.valid()) {
        _replacer.Unpin(frame);
        _load_cv.notify_all();
    }
}

}  // namespace minidb::storage
