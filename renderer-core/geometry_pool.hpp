#pragma once

#include <GLES3/gl3.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace iosmaps {

struct GeometrySlice {
    unsigned backend = 0;
    GLuint name = 0;
    std::size_t offset = 0, length = 0;
    std::uint64_t revision = 0;
};

// Purpose: signal bounded storage pressure separately from API/candidate errors.
// Invocation: render-owner admission before creating a dedicated store or slab.
// Contract: no retry loop, extra staging allocation or mutation on rejection.
// Verification: pool verifier checks unchanged committed/live bytes after rejection.
class GeometryDeferred : public std::runtime_error {
public:
    GeometryDeferred() : std::runtime_error("geometry-capacity-defer") {}
};

// Purpose: bounded ordinary static-geometry suballocation with one physical ledger.
// Invocation: RetainedGpuBuffer on the render owner; seal after every consumer and
// poll at the next callback. There are no GL calls in the destructor.
// Contract: dedicated current buffers and ordinary slabs share the 192 MiB cap.
// Vertex/index/instance slices share neutral COPY_WRITE storage. Never overwrite
// retired bytes until their frame fence signals. A timeout is pending; wait errors
// quarantine the whole batch. No CPU waits, age expiry, compaction or per-piece flush.
// Verification: host real-byte parity, nonzero offsets, exhaustion, retirement/reuse,
// both ordinary fill variants and real EGL destruction/recreation.
class GeometryPool {
public:
    explicit GeometryPool(std::size_t limit = 192U << 20, std::size_t slab = 1U << 20)
        : limit_(limit), slabSize_(slab) {}
    GeometryPool(const GeometryPool&) = delete;
    GeometryPool& operator=(const GeometryPool&) = delete;
    struct Stats {
        std::size_t committed = 0, live = 0, retired = 0;
        std::uint64_t allocations = 0, updates = 0, maps = 0, unmaps = 0, reuses = 0;
        GLenum waitError = GL_NO_ERROR;
    } stats;

    GeometrySlice allocate(std::size_t bytes) {
        if (bytes == 0) return {1, 0, 0, 0, ++revision_};
        if (bytes > limit_ || bytes > static_cast<std::size_t>(PTRDIFF_MAX) - 15) throw GeometryDeferred();
        const auto size = align(bytes);
        for (auto& slab : slabs_) for (auto range = slab.free.begin(); range != slab.free.end(); ++range) {
            if (range->second < size) continue;
            const auto base = range->first, remaining = range->second - size;
            slab.free.erase(range);
            if (remaining) slab.free.emplace(base + size, remaining);
            stats.live += bytes; ++stats.reuses;
            return {1, slab.name, base, bytes, ++revision_};
        }
        const auto capacity = std::max(size, std::min(slabSize_, limit_));
        requireCapacity(capacity);
        GLuint name = 0;
        glGenBuffers(1, &name); glBindBuffer(GL_COPY_WRITE_BUFFER, name);
        glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(capacity), nullptr, GL_STATIC_DRAW);
        auto error = glGetError();
        if (!name || error != GL_NO_ERROR) {
            if (name) glDeleteBuffers(1, &name);
            throw std::runtime_error("ordinary slab allocation GLES error " + std::to_string(error));
        }
        Slab slab{name, capacity, {}};
        if (capacity > size) slab.free.emplace(size, capacity - size);
        slabs_.push_back(std::move(slab));
        stats.committed += capacity; stats.live += bytes; ++stats.allocations;
        return {1, name, 0, bytes, ++revision_};
    }

    // Purpose: compare core subdata and ordinary map/unmap using identical slices.
    // Invocation: one final native CPU-vector copy, not a producer-direct claim.
    // Contract: mapping uses unused owned ranges; unmap must finish before drawing.
    // Invalid ranges are rejected before GL access. Callers discard a failed candidate.
    // Verification: byte/pixel parity and exact map/update operation counters.
    void fill(const GeometrySlice& slice, const std::uint8_t* bytes, bool mapped) {
        if (!slice.length) return;
        const auto& slab = find(slice.name);
        if (slice.backend != 1 || slice.offset > slab.capacity || slice.length > slab.capacity - slice.offset || !bytes)
            throw std::invalid_argument("Invalid ordinary fill range");
        glBindBuffer(GL_COPY_WRITE_BUFFER, slice.name);
        if (mapped) {
            void* destination = glMapBufferRange(GL_COPY_WRITE_BUFFER, slice.offset, slice.length,
                GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
            ++stats.maps;
            if (!destination) throw std::runtime_error("ordinary map GLES error " + std::to_string(glGetError()));
            std::memcpy(destination, bytes, slice.length);
            const auto valid = glUnmapBuffer(GL_COPY_WRITE_BUFFER); ++stats.unmaps;
            if (!valid) throw std::runtime_error("ordinary unmap invalidated store");
        } else {
            glBufferSubData(GL_COPY_WRITE_BUFFER, slice.offset, slice.length, bytes); ++stats.updates;
        }
        const auto error = glGetError();
        if (error != GL_NO_ERROR) throw std::runtime_error("ordinary fill GLES error " + std::to_string(error));
    }

    // Purpose: return an allocation that has never been published or drawn.
    // Invocation: candidate fill/partial-construction rollback, same GL command stream.
    // Contract: preceding writes are ordered before later writes; no GPU reader exists.
    // Verification: injected indexed-construction rollback and retry without live drift.
    void discard(const GeometrySlice& slice) {
        if (!slice.length) return;
        freeRange(slice); stats.live -= slice.length;
    }
    void retire(const GeometrySlice& slice) {
        if (!slice.length) return;
        pending_.push_back(slice); stats.live -= slice.length; stats.retired += slice.length;
    }
    void reserveDedicated(std::size_t bytes) { requireCapacity(bytes); stats.committed += bytes; stats.live += bytes; }
    void cancelDedicated(GLuint name, std::size_t bytes) {
        if (name) glDeleteBuffers(1, &name);
        stats.committed -= bytes; stats.live -= bytes;
    }
    void retireDedicated(GLuint name, std::size_t bytes) { retire({0, name, 0, bytes, 0}); }

    // Purpose: coalesce retirement fences after the callback's map/fade/nav consumers.
    // Invocation: NativeGpuRenderer finally, including early-return frames.
    // Contract: exactly one flush for a nonempty retirement batch; pending fence
    // creation/errors quarantine storage rather than recycling an unproven range.
    // Verification: delayed-fence tests, zero-timeout polling and live-range readback.
    void seal() {
        if (pending_.empty()) return;
        GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        const auto error = glGetError();
        batches_.push_back({fence, std::move(pending_), !fence || error != GL_NO_ERROR});
        pending_.clear();
        if (!fence || error != GL_NO_ERROR) stats.waitError = error ? error : GL_INVALID_OPERATION;
        glFlush();
    }
    bool poll() {
        for (auto batch = batches_.begin(); batch != batches_.end();) {
            if (batch->quarantined) { ++batch; continue; }
            const auto status = glClientWaitSync(batch->fence, 0, 0);
            if (status == GL_WAIT_FAILED) {
                stats.waitError = glGetError();
                if (!stats.waitError) stats.waitError = GL_INVALID_OPERATION;
                batch->quarantined = true; ++batch; continue;
            }
            if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) { ++batch; continue; }
            for (const auto& slice : batch->slices) {
                if (slice.backend == 0) {
                    glDeleteBuffers(1, &slice.name); stats.committed -= slice.length;
                } else freeRange(slice);
                stats.retired -= slice.length;
            }
            glDeleteSync(batch->fence); batch = batches_.erase(batch);
        }
        return !pending_.empty() || std::any_of(batches_.begin(), batches_.end(), [](const Batch& batch) { return !batch.quarantined; });
    }
    void release(bool current) {
        if (current) {
            for (const auto& slab : slabs_) glDeleteBuffers(1, &slab.name);
            for (const auto& slice : pending_) if (slice.backend == 0) glDeleteBuffers(1, &slice.name);
            for (const auto& batch : batches_) {
                for (const auto& slice : batch.slices) if (slice.backend == 0) glDeleteBuffers(1, &slice.name);
                if (batch.fence) glDeleteSync(batch.fence);
            }
        }
        slabs_.clear(); pending_.clear(); batches_.clear(); stats = {};
    }

private:
    struct Slab { GLuint name; std::size_t capacity; std::map<std::size_t, std::size_t> free; };
    struct Batch { GLsync fence; std::vector<GeometrySlice> slices; bool quarantined; };
    std::vector<Slab> slabs_;
    std::vector<GeometrySlice> pending_;
    std::vector<Batch> batches_;
    std::size_t limit_, slabSize_;
    std::uint64_t revision_ = 0;
    static std::size_t align(std::size_t n) { return (n + 15) & ~std::size_t(15); }
    Slab& find(GLuint name) {
        auto it = std::find_if(slabs_.begin(), slabs_.end(), [name](const Slab& slab) { return slab.name == name; });
        if (it == slabs_.end()) throw std::invalid_argument("Unknown geometry slab");
        return *it;
    }
    void freeRange(const GeometrySlice& slice) {
        auto& ranges = find(slice.name).free;
        auto next = ranges.lower_bound(slice.offset);
        std::size_t base = slice.offset, size = align(slice.length);
        if (next != ranges.begin()) {
            auto previous = std::prev(next);
            if (previous->first + previous->second == base) {
                base = previous->first; size += previous->second; ranges.erase(previous);
            }
        }
        if (next != ranges.end() && base + size == next->first) { size += next->second; ranges.erase(next); }
        ranges.emplace(base, size);
    }
    void requireCapacity(std::size_t bytes) {
        // Empty slabs may be dropped under pressure; live and retired space stays charged.
        for (auto slab = slabs_.begin(); bytes > limit_ - stats.committed && slab != slabs_.end();) {
            if (slab->free.size() == 1 && slab->free.begin()->first == 0 && slab->free.begin()->second == slab->capacity) {
                glDeleteBuffers(1, &slab->name); stats.committed -= slab->capacity; slab = slabs_.erase(slab);
            } else ++slab;
        }
        if (bytes > limit_ - stats.committed) throw GeometryDeferred();
    }
};

} // namespace iosmaps
