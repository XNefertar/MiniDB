#include "minidb/storage/buffer_pool_manager.h"

#include <limits>
#include <utility>

namespace minidb::storage {

BufferPoolManager::BufferPoolManager(std::size_t num_frames, DiskManager* disk,
                                     WalFlushCallback wal_flush)
    : replacer_(num_frames),
      disk_(disk),
      wal_flush_(std::move(wal_flush)) {
    constexpr std::size_t kMaxFrames =
        std::numeric_limits<common::FrameId>::max();
    if (disk_ == nullptr || num_frames == 0 || num_frames > kMaxFrames) {
        valid_ = false;
        return;
    }
    frames_.reserve(num_frames);
    free_list_.reserve(num_frames);
    for (std::size_t i = 0; i < num_frames; ++i) {
        frames_.push_back(std::make_unique<Frame>());
        free_list_.push_back(static_cast<common::FrameId>(i));
    }
    valid_ = true;
}

bool BufferPoolManager::SelectVictimLocked(
    bool allow_dirty, common::FrameId& out_frame) noexcept {
    for (std::size_t attempt = 0; attempt < frames_.size(); ++attempt) {
        common::FrameId frame_id = common::kInvalidFrameId;
        if (!replacer_.Victim(&frame_id)) {
            return false;
        }
        Frame& frame = *frames_[frame_id];
        if (frame.pin_count != 0 || frame.loading) {
            continue;
        }
        if (!allow_dirty && frame.dirty) {
            replacer_.Unpin(frame_id);
            continue;
        }
        out_frame = frame_id;
        return true;
    }
    return false;
}

bool BufferPoolManager::ReserveFrameForLoadLocked(
    common::PageId new_id, common::FrameId& out_frame,
    common::PageId& old_id, bool& old_dirty) {
    out_frame = common::kInvalidFrameId;
    old_id = common::PageId{};
    old_dirty = false;

    if (!free_list_.empty()) {
        out_frame = free_list_.back();
        free_list_.pop_back();
        Frame& frame = *frames_[out_frame];
        frame.loading = true;
        frame.pin_count = 1;
        frame.dirty = false;
        frame.page_id = common::PageId{};
        page_table_[new_id] = out_frame;
        return true;
    }

    common::FrameId victim = common::kInvalidFrameId;
    if (!SelectVictimLocked(/*allow_dirty=*/true, victim)) {
        return false;
    }
    Frame& frame = *frames_[victim];
    old_id = frame.page_id;
    old_dirty = frame.dirty;
    frame.loading = true;
    frame.pin_count = 1;
    out_frame = victim;
    page_table_[new_id] = out_frame;
    return true;
}

common::Status BufferPoolManager::WriteBackPage(common::PageId id,
                                                const Page& page) {
    if (wal_flush_ && page.PageLsn() > 0) {
        const common::Status status = wal_flush_(page.PageLsn());
        if (!status.ok()) {
            std::lock_guard<std::mutex> lock(table_mutex_);
            ++wal_flush_failures_;
            return status;
        }
    }
    Page snapshot = page;
    snapshot.ClearDirty();
    snapshot.UpdateChecksum();
    const common::Status status = disk_->WritePage(id, snapshot);
    if (!status.ok()) {
        std::lock_guard<std::mutex> lock(table_mutex_);
        ++io_errors_;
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
            std::unique_lock<std::mutex> lock(table_mutex_);
            auto it = page_table_.find(id);
            if (it != page_table_.end()) {
                frame_id = it->second;
                Frame& frame = *frames_[frame_id];
                if (frame.loading) {
                    load_cv_.wait(lock);
                    continue;
                }
                ++frame.pin_count;
                replacer_.Pin(frame_id);
                replacer_.SetReferenced(frame_id);
                ++cache_hits_;
            } else {
                if (!ReserveFrameForLoadLocked(id, frame_id, victim_id,
                                               victim_was_dirty)) {
                    return common::Status::Error(
                        common::ErrorCode::kBufferPoolExhausted,
                        "all buffer pool frames are pinned");
                }
                do_load = true;
                ++cache_misses_;
            }
        }

        if (do_load) {
            Frame& frame = *frames_[frame_id];
            common::Status status = common::Status::Ok();
            bool victim_flushed = false;

            if (victim_id.valid() && victim_was_dirty) {
                status = WriteBackPage(victim_id, frame.page);
                if (status.ok()) {
                    victim_flushed = true;
                    frame.page.ClearDirty();
                    frame.page.UpdateChecksum();
                    std::lock_guard<std::mutex> lock(table_mutex_);
                    frame.dirty = false;
                    ++pages_flushed_;
                }
            }

            Page loaded_page;
            if (status.ok()) {
                auto read_result = disk_->ReadPage(id);
                if (!read_result.ok()) {
                    status = read_result.status();
                    std::lock_guard<std::mutex> lock(table_mutex_);
                    ++io_errors_;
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
                std::lock_guard<std::mutex> lock(table_mutex_);
                Frame& locked_frame = *frames_[frame_id];
                if (status.ok()) {
                    if (victim_id.valid()) {
                        auto old_it = page_table_.find(victim_id);
                        if (old_it != page_table_.end() &&
                            old_it->second == frame_id) {
                            page_table_.erase(old_it);
                        }
                    }
                    locked_frame.page = std::move(loaded_page);
                    locked_frame.page_id = id;
                    locked_frame.dirty = false;
                    locked_frame.loading = false;
                    locked_frame.pin_count = 1;
                    replacer_.SetReferenced(frame_id);
                    if (victim_id.valid()) {
                        ++evictions_;
                    }
                    load_cv_.notify_all();
                } else {
                    install_failed = true;
                    auto new_it = page_table_.find(id);
                    if (new_it != page_table_.end() &&
                        new_it->second == frame_id) {
                        page_table_.erase(new_it);
                    }
                    if (victim_id.valid()) {
                        page_table_[victim_id] = frame_id;
                        locked_frame.page_id = victim_id;
                        locked_frame.dirty =
                            victim_was_dirty && !victim_flushed;
                    } else {
                        locked_frame.page_id = common::PageId{};
                        locked_frame.page = Page{};
                        locked_frame.dirty = false;
                        free_list_.push_back(frame_id);
                    }
                    locked_frame.loading = false;
                    locked_frame.pin_count = 0;
                    if (victim_id.valid()) {
                        replacer_.Unpin(frame_id);
                    }
                    load_cv_.notify_all();
                }
            }
            if (install_failed) {
                return status;
            }
        }

        Frame& frame = *frames_[frame_id];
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

    auto alloc_result = disk_->AllocatePage();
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
        std::lock_guard<std::mutex> lock(table_mutex_);
        reserved = ReserveFrameForLoadLocked(new_id, frame_id, victim_id,
                                            victim_was_dirty);
    }
    if (!reserved) {
        (void)disk_->FreePage(new_id);
        return common::Status::Error(common::ErrorCode::kBufferPoolExhausted,
                                     "all buffer pool frames are pinned");
    }

    Frame& frame = *frames_[frame_id];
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
            std::lock_guard<std::mutex> lock(table_mutex_);
            auto new_it = page_table_.find(new_id);
            if (new_it != page_table_.end() &&
                new_it->second == frame_id) {
                page_table_.erase(new_it);
            }
            Frame& locked_frame = *frames_[frame_id];
            if (victim_id.valid()) {
                page_table_[victim_id] = frame_id;
                locked_frame.page_id = victim_id;
                locked_frame.dirty = true;
                locked_frame.loading = false;
                locked_frame.pin_count = 0;
                replacer_.Unpin(frame_id);
            } else {
                locked_frame.page_id = common::PageId{};
                locked_frame.page = Page{};
                locked_frame.dirty = false;
                locked_frame.loading = false;
                locked_frame.pin_count = 0;
                free_list_.push_back(frame_id);
            }
            load_cv_.notify_all();
        }
        (void)disk_->FreePage(new_id);
        return status;
    }

    Page page;
    page.Init(PageType::kData, new_id);
    {
        std::lock_guard<std::mutex> lock(table_mutex_);
        if (victim_id.valid()) {
            auto old_it = page_table_.find(victim_id);
            if (old_it != page_table_.end() &&
                old_it->second == frame_id) {
                page_table_.erase(old_it);
            }
        }
        frame.page = std::move(page);
        frame.page_id = new_id;
        frame.dirty = true;
        frame.loading = false;
        frame.pin_count = 1;
        replacer_.SetReferenced(frame_id);
        ++pages_created_;
        if (victim_id.valid()) {
            ++evictions_;
        }
        if (victim_flushed) {
            ++pages_flushed_;
        }
        load_cv_.notify_all();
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
        std::unique_lock<std::mutex> lock(table_mutex_);
        auto it = page_table_.find(id);
        if (it == page_table_.end()) {
            return common::Status::Ok();
        }
        frame_id = it->second;
        Frame& frame = *frames_[frame_id];
        if (frame.loading) {
            load_cv_.wait(lock);
            continue;
        }
        ++frame.pin_count;
        replacer_.Pin(frame_id);
        break;
    }

    Frame& frame = *frames_[frame_id];
    frame.latch.lock();

    bool dirty = false;
    {
        std::lock_guard<std::mutex> lock(table_mutex_);
        dirty = frame.dirty;
    }

    common::Status status = common::Status::Ok();
    if (dirty) {
        status = WriteBackPage(id, frame.page);
        if (status.ok()) {
            frame.page.ClearDirty();
            frame.page.UpdateChecksum();
            std::lock_guard<std::mutex> lock(table_mutex_);
            frame.dirty = false;
            ++pages_flushed_;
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
        std::lock_guard<std::mutex> lock(table_mutex_);
        dirty_ids.reserve(frames_.size());
        for (const auto& frame_ptr : frames_) {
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
        std::lock_guard<std::mutex> lock(table_mutex_);
        if (!SelectVictimLocked(/*allow_dirty=*/flush_dirty, frame_id)) {
            return common::Status::Error(
                common::ErrorCode::kBufferPoolExhausted,
                "no evictable page in buffer pool");
        }
        Frame& frame = *frames_[frame_id];
        victim_id = frame.page_id;
        victim_dirty = frame.dirty;
        frame.loading = true;
        frame.pin_count = 1;
    }

    Frame& frame = *frames_[frame_id];
    bool victim_flushed = false;
    if (victim_dirty) {
        const common::Status status = WriteBackPage(victim_id, frame.page);
        if (!status.ok()) {
            std::lock_guard<std::mutex> lock(table_mutex_);
            frame.loading = false;
            frame.pin_count = 0;
            frame.dirty = true;
            replacer_.Unpin(frame_id);
            load_cv_.notify_all();
            return status;
        }
        victim_flushed = true;
        frame.page.ClearDirty();
        frame.page.UpdateChecksum();
    }

    {
        std::lock_guard<std::mutex> lock(table_mutex_);
        auto it = page_table_.find(victim_id);
        if (it != page_table_.end() && it->second == frame_id) {
            page_table_.erase(it);
        }
        frame.page_id = common::PageId{};
        frame.page = Page{};
        frame.dirty = false;
        frame.loading = false;
        frame.pin_count = 0;
        free_list_.push_back(frame_id);
        ++evictions_;
        if (victim_flushed) {
            ++pages_flushed_;
        }
        load_cv_.notify_all();
    }
    return victim_id;
}

BufferPoolStats BufferPoolManager::Stats() const {
    BufferPoolStats stats;
    std::lock_guard<std::mutex> lock(table_mutex_);
    stats.num_frames = frames_.size();
    for (const auto& frame_ptr : frames_) {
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
    stats.cache_hits = cache_hits_;
    stats.cache_misses = cache_misses_;
    stats.evictions = evictions_;
    stats.pages_flushed = pages_flushed_;
    stats.pages_created = pages_created_;
    stats.io_errors = io_errors_;
    stats.wal_flush_failures = wal_flush_failures_;
    return stats;
}

bool BufferPoolManager::IsResident(common::PageId id) const {
    std::lock_guard<std::mutex> lock(table_mutex_);
    auto it = page_table_.find(id);
    if (it == page_table_.end()) {
        return false;
    }
    const Frame& frame = *frames_[it->second];
    return !frame.loading;
}

Page* BufferPoolManager::PageForFrame(common::FrameId frame) noexcept {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= frames_.size()) {
        return nullptr;
    }
    return &frames_[frame]->page;
}

void BufferPoolManager::MarkFrameDirty(common::FrameId frame) {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= frames_.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(table_mutex_);
    frames_[frame]->dirty = true;
}

void BufferPoolManager::UnlockFrameLatch(common::FrameId frame,
                                         PageLatchMode mode) noexcept {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= frames_.size()) {
        return;
    }
    if (mode == PageLatchMode::kShared) {
        frames_[frame]->latch.unlock_shared();
    } else if (mode == PageLatchMode::kExclusive) {
        frames_[frame]->latch.unlock();
    }
}

void BufferPoolManager::UnpinFrame(common::FrameId frame) {
    if (frame == common::kInvalidFrameId ||
        static_cast<std::size_t>(frame) >= frames_.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(table_mutex_);
    Frame& f = *frames_[frame];
    if (f.pin_count > 0) {
        --f.pin_count;
    }
    if (f.pin_count == 0 && !f.loading && f.page_id.valid()) {
        replacer_.Unpin(frame);
        load_cv_.notify_all();
    }
}

}  // namespace minidb::storage
