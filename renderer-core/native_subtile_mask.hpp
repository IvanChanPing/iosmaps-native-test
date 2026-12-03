#pragma once

#include "native_coverage.hpp"
#include <array>

namespace iosmaps {

// Purpose: preserve the native per-resource subtile visibility mask during refinement.
// Invocation: scene assembly marks eligible finer regions of one resident source tile.
// Contract: one canonical source tile/world copy/layer revision per instance. Rows are
// X-major and bits are Y-major, as in VectorKit's markSubtileVisibleInClipMask. Resolution
// grows by powers of two and never shrinks; existing visible cells expand when it grows.
// Native limit: five levels of subdivision, or 32x32 cells. Deeper regions are quantized
// to that grid. Same/coarser requests do not use this partial-mask API. No I/O, GPU calls,
// platform objects or shared mutable state; publish an immutable copy with the scene.
// Verification: original 0x1b656b80c, ev_e1d3510d1fdde38e7c95840acb8ccb2da346e0ee7029c429a69fa76b27d05f5a;
// verify_coverage.cpp checks resize/mark ordering against the retained real tile identities.
class SubtileMask {
public:
    explicit SubtileMask(CoverageKey source) : source_(source) {
        if (source.z > 30 || source.x >= (std::uint64_t{1} << source.z) ||
            source.y >= (std::uint64_t{1} << source.z)) {
            throw std::invalid_argument("Mask source requires canonical Mercator XYZ");
        }
    }

    // Purpose: make a descendant's region visible without erasing earlier regions.
    // Invocation: called only after the region's required layer group is ready.
    // Contract: rejects unrelated/noncanonical keys; duplicate marks are idempotent.
    // Verification: coarse-to-fine and fine-to-coarse real-key sequences in host checks.
    void mark(CoverageKey region) {
        if (region.z <= source_.z || region.z > 30) {
            throw std::invalid_argument("Partial mask requires a finer region");
        }
        const unsigned difference = region.z - source_.z;
        if ((region.x >> difference) != source_.x ||
            (region.y >> difference) != source_.y) {
            throw std::invalid_argument("Mask region is outside its source tile");
        }
        const unsigned depth = std::min(difference, maximum_depth);
        const unsigned requested_resolution = 1U << depth;
        if (requested_resolution > resolution_) {
            const auto old = rows_;
            const unsigned scale = requested_resolution / resolution_;
            rows_.fill(0);
            for (unsigned x = 0; x < requested_resolution; ++x) {
                for (unsigned y = 0; y < requested_resolution; ++y) {
                    if ((old[x / scale] & (std::uint32_t{1} << (y / scale))) != 0) {
                        rows_[x] |= std::uint32_t{1} << y;
                    }
                }
            }
            resolution_ = requested_resolution;
        }
        const unsigned discard = difference - depth;
        const unsigned scale = resolution_ / requested_resolution;
        const unsigned x0 = ((region.x >> discard) & (requested_resolution - 1)) * scale;
        const unsigned y0 = ((region.y >> discard) & (requested_resolution - 1)) * scale;
        for (unsigned x = x0; x < x0 + scale; ++x) {
            for (unsigned y = y0; y < y0 + scale; ++y) {
                rows_[x] |= std::uint32_t{1} << y;
            }
        }
    }

    unsigned resolution() const { return resolution_; }
    bool visible(unsigned x, unsigned y) const {
        return x < resolution_ && y < resolution_ &&
               (rows_[x] & (std::uint32_t{1} << y)) != 0;
    }
    unsigned visible_cells() const {
        unsigned count = 0;
        for (unsigned x = 0; x < resolution_; ++x) {
            for (unsigned y = 0; y < resolution_; ++y) count += visible(x, y);
        }
        return count;
    }

private:
    static constexpr unsigned maximum_depth = 5;
    CoverageKey source_;
    unsigned resolution_ = 1;
    std::array<std::uint32_t, 1U << maximum_depth> rows_{};
};

}  // namespace iosmaps
