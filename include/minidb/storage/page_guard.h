#pragma once

#include "minidb/common/types.h"
#include "minidb/storage/page.h"

#include <cstdint>

namespace minidb::storage {

class BufferPoolManager;

enum class PageLatchMode : std::uint8_t {
    kNone = 0,
    kShared,
    kExclusive,
};

// RAII handle for a pinned buffer-pool frame.
// Construction order: pin -> acquire page latch.
// Destruction order: mark dirty -> release page latch -> unpin.
// The raw Page pointer returned by GetPage() is valid only while the guard
// (or a successor obtained by move) is alive.
class PageGuard {
public:
    PageGuard() noexcept = default;
    PageGuard(BufferPoolManager* bpm, common::FrameId frame,
              PageLatchMode mode) noexcept;
    PageGuard(PageGuard&& other) noexcept;
    PageGuard& operator=(PageGuard&& other) noexcept;
    PageGuard(const PageGuard&) = delete;
    PageGuard& operator=(const PageGuard&) = delete;
    ~PageGuard();

    Page* GetPage() noexcept;
    const Page* GetPage() const noexcept;
    PageLatchMode Mode() const noexcept { return mode_; }
    explicit operator bool() const noexcept { return held_; }

    // Marks the frame dirty. Callers must also keep the page checksum
    // consistent (SlottedPage does this automatically).
    void MarkDirty() noexcept;

    // Releases the latch and pin early.
    void Drop() noexcept;

private:
    BufferPoolManager* bpm_{nullptr};
    common::FrameId frame_{common::kInvalidFrameId};
    PageLatchMode mode_{PageLatchMode::kNone};
    bool held_{false};
};

}  // namespace minidb::storage
