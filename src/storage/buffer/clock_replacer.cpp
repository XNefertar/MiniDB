#include "minidb/storage/clock_replacer.h"

namespace minidb::storage {

ClockReplacer::ClockReplacer(std::size_t capacity) : slots_(capacity) {}

bool ClockReplacer::Victim(common::FrameId* out_frame) noexcept {
    if (out_frame == nullptr || slots_.empty() || evictable_ == 0) {
        return false;
    }
    const std::size_t capacity = slots_.size();
    // A referenced slot is cleared on the first pass and evicted on the next.
    const std::size_t max_steps = capacity * 2 + 1;
    for (std::size_t step = 0; step < max_steps; ++step) {
        const std::size_t index = hand_;
        hand_ = (hand_ + 1) % capacity;
        Slot& slot = slots_[index];
        if (!slot.present) {
            continue;
        }
        if (slot.referenced) {
            slot.referenced = false;
            continue;
        }
        slot.present = false;
        --evictable_;
        *out_frame = static_cast<common::FrameId>(index);
        return true;
    }
    return false;
}

void ClockReplacer::Pin(common::FrameId frame) noexcept {
    if (!InRange(frame)) {
        return;
    }
    Slot& slot = slots_[frame];
    if (slot.present) {
        slot.present = false;
        --evictable_;
    }
}

void ClockReplacer::Unpin(common::FrameId frame) noexcept {
    if (!InRange(frame)) {
        return;
    }
    Slot& slot = slots_[frame];
    if (!slot.present) {
        slot.present = true;
        ++evictable_;
    }
}

void ClockReplacer::SetReferenced(common::FrameId frame) noexcept {
    if (!InRange(frame)) {
        return;
    }
    slots_[frame].referenced = true;
}

bool ClockReplacer::IsEvictable(common::FrameId frame) const noexcept {
    return InRange(frame) && slots_[frame].present;
}

void ClockReplacer::Clear() noexcept {
    for (auto& slot : slots_) {
        slot = Slot{};
    }
    hand_ = 0;
    evictable_ = 0;
}

}  // namespace minidb::storage
