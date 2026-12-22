#include "minidb/storage/page_guard.h"

#include "minidb/storage/buffer_pool_manager.h"

#include <utility>

namespace minidb::storage {

PageGuard::PageGuard(BufferPoolManager* bpm, common::FrameId frame,
                     PageLatchMode mode) noexcept
    : bpm_(bpm),
      frame_(frame),
      mode_(mode),
      held_(bpm != nullptr && frame != common::kInvalidFrameId) {}

PageGuard::PageGuard(PageGuard&& other) noexcept
    : bpm_(other.bpm_),
      frame_(other.frame_),
      mode_(other.mode_),
      held_(other.held_) {
    other.bpm_ = nullptr;
    other.frame_ = common::kInvalidFrameId;
    other.mode_ = PageLatchMode::kNone;
    other.held_ = false;
}

PageGuard& PageGuard::operator=(PageGuard&& other) noexcept {
    if (this != &other) {
        Drop();
        bpm_ = other.bpm_;
        frame_ = other.frame_;
        mode_ = other.mode_;
        held_ = other.held_;
        other.bpm_ = nullptr;
        other.frame_ = common::kInvalidFrameId;
        other.mode_ = PageLatchMode::kNone;
        other.held_ = false;
    }
    return *this;
}

PageGuard::~PageGuard() {
    Drop();
}

Page* PageGuard::GetPage() noexcept {
    if (!held_ || bpm_ == nullptr) {
        return nullptr;
    }
    return bpm_->PageForFrame(frame_);
}

const Page* PageGuard::GetPage() const noexcept {
    if (!held_ || bpm_ == nullptr) {
        return nullptr;
    }
    return bpm_->PageForFrame(frame_);
}

void PageGuard::MarkDirty() noexcept {
    if (held_ && bpm_ != nullptr) {
        bpm_->MarkFrameDirty(frame_);
    }
}

void PageGuard::Drop() noexcept {
    if (!held_) {
        bpm_ = nullptr;
        frame_ = common::kInvalidFrameId;
        mode_ = PageLatchMode::kNone;
        return;
    }
    if (bpm_ != nullptr) {
        Page* page = bpm_->PageForFrame(frame_);
        if (page != nullptr && page->IsDirty()) {
            bpm_->MarkFrameDirty(frame_);
        }
        bpm_->UnlockFrameLatch(frame_, mode_);
        bpm_->UnpinFrame(frame_);
    }
    bpm_ = nullptr;
    frame_ = common::kInvalidFrameId;
    mode_ = PageLatchMode::kNone;
    held_ = false;
}

}  // namespace minidb::storage
