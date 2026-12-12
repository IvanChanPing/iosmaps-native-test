#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <functional>

namespace iosmaps::core {
// Purpose: replace repeated full quad-array scans with the same lowest-free-index selection.
// Invocation: VkLabels rebuilds this index once on a layout frame, then releases/shrinks/acquires slots.
// Contract: fixed storage; standard min-heap ordering; render-thread only; caller releases each owned slot once.
// Fade-only frames do no index work. Reset observes authoritative used flags, including completed fades.
// Verification: glyph_check compares every allocation/count with the former scan under churn and exhaustion.
template<std::size_t Capacity> class FreeLabelSlots {
    std::array<unsigned, Capacity> slots_{};
    std::size_t count_ = 0;
public:
    template<class Used> void reset(Used&& used) {
        count_ = 0;
        for (unsigned i = 0; i < Capacity; ++i) if (!used(i)) slots_[count_++] = i;
        std::make_heap(slots_.begin(), slots_.begin() + count_, std::greater<unsigned>{});
    }
    std::size_t size() const { return count_; }
    unsigned take() {
        assert(count_ > 0);
        std::pop_heap(slots_.begin(), slots_.begin() + count_, std::greater<unsigned>{});
        return slots_[--count_];
    }
    void release(unsigned index) {
        assert(index < Capacity && count_ < Capacity);
        slots_[count_++] = index;
        std::push_heap(slots_.begin(), slots_.begin() + count_, std::greater<unsigned>{});
    }
};
}
