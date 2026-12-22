#include "minidb/storage/page_guard.h"

#include "minidb/storage/buffer_pool_manager.h"

#include <utility>

namespace minidb::storage {

PageGuard::PageGuard(BufferPoolManager* bpm, common::FrameId frame,
                     PageLatchMode mode) noexcept
    : _bpm(bpm),
      _frame(frame),
      _mode(mode),
      _held(bpm != nullptr && frame != common::kInvalidFrameId) {}

PageGuard::PageGuard(PageGuard&& other) noexcept
    : _bpm(other._bpm),
      _frame(other._frame),
      _mode(other._mode),
      _held(other._held) {
    other._bpm = nullptr;
    other._frame = common::kInvalidFrameId;
    other._mode = PageLatchMode::kNone;
    other._held = false;
}

PageGuard& PageGuard::operator=(PageGuard&& other) noexcept {
    if (this != &other) {
        Drop();
        _bpm = other._bpm;
        _frame = other._frame;
        _mode = other._mode;
        _held = other._held;
        other._bpm = nullptr;
        other._frame = common::kInvalidFrameId;
        other._mode = PageLatchMode::kNone;
        other._held = false;
    }
    return *this;
}

PageGuard::~PageGuard() {
    Drop();
}

Page* PageGuard::GetPage() noexcept {
    if (!_held || _bpm == nullptr) {
        return nullptr;
    }
    return _bpm->PageForFrame(_frame);
}

const Page* PageGuard::GetPage() const noexcept {
    if (!_held || _bpm == nullptr) {
        return nullptr;
    }
    return _bpm->PageForFrame(_frame);
}

void PageGuard::MarkDirty() noexcept {
    if (_held && _bpm != nullptr) {
        _bpm->MarkFrameDirty(_frame);
    }
}

void PageGuard::Drop() noexcept {
    if (!_held) {
        _bpm = nullptr;
        _frame = common::kInvalidFrameId;
        _mode = PageLatchMode::kNone;
        return;
    }
    if (_bpm != nullptr) {
        Page* page = _bpm->PageForFrame(_frame);
        if (page != nullptr && page->IsDirty()) {
            _bpm->MarkFrameDirty(_frame);
        }
        _bpm->UnlockFrameLatch(_frame, _mode);
        _bpm->UnpinFrame(_frame);
    }
    _bpm = nullptr;
    _frame = common::kInvalidFrameId;
    _mode = PageLatchMode::kNone;
    _held = false;
}

}  // namespace minidb::storage
