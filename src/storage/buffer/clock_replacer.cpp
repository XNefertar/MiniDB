#include "minidb/storage/clock_replacer.h"

namespace minidb::storage {

ClockReplacer::ClockReplacer(std::size_t capacity) : _slots(capacity) {}

bool ClockReplacer::Victim(common::FrameId* out_frame) noexcept {
    if (out_frame == nullptr || _slots.empty() || _evictable == 0) {
        return false;
    }
    const std::size_t capacity = _slots.size();
    // A referenced slot is cleared on the first pass and evicted on the next.
    const std::size_t max_steps = capacity * 2 + 1;
    for (std::size_t step = 0; step < max_steps; ++step) {
        const std::size_t index = _hand;
        _hand = (_hand + 1) % capacity;
        Slot& slot = _slots[index];
        if (!slot.present) {
            continue;
        }
        if (slot.referenced) {
            slot.referenced = false;
            continue;
        }
        slot.present = false;
        --_evictable;
        *out_frame = static_cast<common::FrameId>(index);
        return true;
    }
    return false;
}

void ClockReplacer::Pin(common::FrameId frame) noexcept {
    if (!InRange(frame)) {
        return;
    }
    Slot& slot = _slots[frame];
    if (slot.present) {
        slot.present = false;
        --_evictable;
    }
}

void ClockReplacer::Unpin(common::FrameId frame) noexcept {
    if (!InRange(frame)) {
        return;
    }
    Slot& slot = _slots[frame];
    if (!slot.present) {
        slot.present = true;
        ++_evictable;
    }
}

void ClockReplacer::SetReferenced(common::FrameId frame) noexcept {
    if (!InRange(frame)) {
        return;
    }
    _slots[frame].referenced = true;
}

bool ClockReplacer::IsEvictable(common::FrameId frame) const noexcept {
    return InRange(frame) && _slots[frame].present;
}

void ClockReplacer::Clear() noexcept {
    for (auto& slot : _slots) {
        slot = Slot{};
    }
    _hand = 0;
    _evictable = 0;
}

}  // namespace minidb::storage
