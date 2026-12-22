#pragma once

#include "minidb/common/types.h"

#include <cstddef>
#include <vector>

namespace minidb::storage {

// Clock (second-chance) replacement policy.
// Not thread-safe by itself; BufferPoolManager serializes access with its
// table mutex. A frame is "evictable" while it is unpinned in the replacer.
class ClockReplacer {
public:
    explicit ClockReplacer(std::size_t capacity);

    // Selects an evictable frame whose reference bit is clear, clearing
    // reference bits along the way. Returns false when no frame is evictable.
    bool Victim(common::FrameId* out_frame) noexcept;

    // Marks a frame as not evictable (pinned).
    void Pin(common::FrameId frame) noexcept;

    // Marks a frame as evictable (unpinned). Preserves its reference bit.
    void Unpin(common::FrameId frame) noexcept;

    // Gives a frame a second chance before eviction.
    void SetReferenced(common::FrameId frame) noexcept;

    bool IsEvictable(common::FrameId frame) const noexcept;

    std::size_t EvictableCount() const noexcept { return _evictable; }
    std::size_t Capacity() const noexcept { return _slots.size(); }

    void Clear() noexcept;

private:
    struct Slot {
        bool present{false};
        bool referenced{false};
    };

    bool InRange(common::FrameId frame) const noexcept {
        return static_cast<std::size_t>(frame) < _slots.size();
    }

    std::vector<Slot> _slots;
    std::size_t _hand{0};
    std::size_t _evictable{0};
};

}  // namespace minidb::storage
