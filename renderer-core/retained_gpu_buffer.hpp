#pragma once

#include <GLES3/gl3.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "geometry_pool.hpp"

namespace iosmaps {

// Purpose: describe a completed geometry allocation without transferring ownership.
// Invocation: TileGpuRenderer ready publication and JNI adoption, never a CPU lease.
// Contract: geometry_pool.hpp defines backend/name/base/length/revision; backend 0
// owns a dedicated name, backend 1 a bounded slab slice. Both retain rebuild bytes.
// Verification: retained-buffer and integrated geometry host checks.

// Purpose: retain static tile vertex/index bytes in one GLES buffer across frames.
// Invocation: render-thread owner calls upload before binding a tile for drawing.
// Contract: one current GLES context and one owning thread; no internal locking.
// CPU bytes remain owned for context recreation. Camera changes do not call replace
// or update. Only explicit content changes mark a half-open byte range dirty.
// Native authority: VectorKit RenderItem::gatherBufferLoadItems, retained evidence
// ev_f8cb009091ae11501103d618e644d11362554fb0797eff10b5fd8fb301b14852.
// This adapter covers static tile buffers only, not frame-slot/dynamic uniforms.
// Platform adaptation: clear dirtiness after successful GLES upload, retaining it
// on errors. No GL calls from the destructor: release while the context is current,
// or contextLost only after its owning context was actually destroyed/lost.
// Verification: verify_retained_gpu_buffer uses real saved tile coordinates and
// GLES readback. Android draw integration and frame-time acceptance are pending.
class RetainedGpuBuffer {
public:
    explicit RetainedGpuBuffer(GLenum target, GeometryPool* pool = nullptr, bool pooled = false, bool mapped = false, unsigned backend = 1)
        : target_(target), pool_(pool), pooled_(pooled), mapped_(mapped), backend_(backend) {
        if (target != GL_ARRAY_BUFFER && target != GL_ELEMENT_ARRAY_BUFFER) {
            throw std::invalid_argument("Static tile buffer requires vertex or index target");
        }
    }
    RetainedGpuBuffer(const RetainedGpuBuffer&) = delete;
    RetainedGpuBuffer& operator=(const RetainedGpuBuffer&) = delete;

    // Purpose: replace a tile resource after data/revision changes, never for a pan.
    // Invocation: owning render thread after receiving complete immutable tile data.
    // Contract: validate byte-size before replacing; resize reallocates on upload.
    // Verification: real three-pool resize/readback checks in the host verifier.
    void replace(std::vector<std::uint8_t> bytes) {
        if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max())) {
            throw std::length_error("Tile buffer exceeds GLES addressable size");
        }
        cancelFill();
        if (bytes.size() != bytes_->size()) allocated_ = false;
        bytes_ = std::make_shared<std::vector<std::uint8_t>>(std::move(bytes));
        dirtyBegin_ = 0;
        dirtyEnd_ = bytes_->size();
    }

    // Purpose: retain the union of explicitly changed byte ranges until upload.
    // Invocation: owning render thread; source must contain count accessible bytes.
    // Contract: reject bounds/null errors before mutation; empty update is a no-op.
    // Verification: real-data range replacement and bounds check in host verifier.
    void update(std::size_t offset, const std::uint8_t* source, std::size_t count) {
        if (offset > bytes_->size() || count > bytes_->size() - offset) {
            throw std::out_of_range("Tile buffer update exceeds content");
        }
        if (count == 0) return;
        if (source == nullptr) throw std::invalid_argument("Missing tile buffer bytes");
        cancelFill();
        if (!bytes_.unique()) bytes_ = std::make_shared<std::vector<std::uint8_t>>(*bytes_);
        std::copy_n(source, count, bytes_->begin() + offset);
        dirtyBegin_ = dirtyBegin_ == dirtyEnd_ ? offset : std::min(dirtyBegin_, offset);
        dirtyEnd_ = std::max(dirtyEnd_, offset + count);
    }

    // Purpose: prepare a missing GPU resource or transfer only the dirty range.
    // Invocation: before drawing on the resource's current owning GLES context.
    // Contract: returns bytes transferred; clean reuse performs no GLES calls.
    // Managed dedicated and pooled stores share a physical ledger. A pooled dirty
    // update writes a new slice and retires the old slice, never live overwrite.
    // Errors throw without clearing dirtiness. The caller handles/report errors;
    // this class never substitutes an empty success or silently retries.
    // Persistent fill publishes on a CPU worker, with no frame-thread wait. Until
    // acquire completion, GeometryPending preserves the candidate and source. An
    // immutable shared vector avoids another staging copy; explicit updates use
    // copy-on-write if a previous lease still owns that source. Cancellation retires
    // the range behind CPU publication then the normal post-consumer GPU fence.
    // Verification: readback after initial/range/resize/context-recreation uploads.
    std::size_t upload() {
        if (bytes_->empty()) return 0;
        if (allocated_ && dirtyBegin_ == dirtyEnd_) return 0;
        if (pool_ && pooled_) {
            GeometrySlice candidate;
            if (backend_ == 2) {
                if (!fill_) {
                    candidate_ = pool_->allocate(bytes_->size(), 2);
                    try { fill_ = pool_->submit(candidate_, bytes_); }
                    catch (...) { pool_->discard(candidate_); candidate_ = {}; throw; }
                }
                if (!fill_->done.load(std::memory_order_acquire)) throw GeometryPending();
                candidate = candidate_; fill_.reset(); candidate_ = {};
            } else {
                candidate = pool_->allocate(bytes_->size());
                try { pool_->fill(candidate, bytes_->data(), mapped_); }
                catch (...) { pool_->discard(candidate); throw; }
            }
            if (slice_.length) pool_->retire(slice_);
            slice_ = candidate; name_ = candidate.name; revision_ = candidate.revision;
            allocated_ = true; dirtyBegin_ = dirtyEnd_ = 0;
            return bytes_->size();
        }
        if (pool_ && !allocated_) {
            // Dedicated method 0 remains a distinct store; its physical bytes stay
            // charged until a frame fence permits deletion of any superseded name.
            pool_->reserveDedicated(bytes_->size());
            GLuint candidate = 0;
            try {
                glGenBuffers(1, &candidate); check("glGenBuffers");
                glBindBuffer(GL_COPY_WRITE_BUFFER, candidate); check("glBindBuffer");
                glBufferData(GL_COPY_WRITE_BUFFER, bytes_->size(), bytes_->data(), GL_STATIC_DRAW); check("glBufferData");
            } catch (...) { pool_->cancelDedicated(candidate, bytes_->size()); throw; }
            if (name_) pool_->retireDedicated(name_, dedicatedBytes_);
            name_ = candidate; dedicatedBytes_ = bytes_->size(); allocated_ = true; ++revision_;
            dirtyBegin_ = dirtyEnd_ = 0; return bytes_->size();
        }
        if (name_ == 0) {
            glGenBuffers(1, &name_);
            check("glGenBuffers");
        }
        // Upload through a neutral binding: an index upload must not change the
        // element-buffer attachment of a previously drawn tile's VAO.
        glBindBuffer(GL_COPY_WRITE_BUFFER, name_);
        check("glBindBuffer");
        std::size_t transferred;
        if (!allocated_) {
            glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(bytes_->size()), bytes_->data(), GL_STATIC_DRAW);
            check("glBufferData");
            allocated_ = true;
            ++revision_;
            transferred = bytes_->size();
        } else {
            transferred = dirtyEnd_ - dirtyBegin_;
            glBufferSubData(GL_COPY_WRITE_BUFFER, static_cast<GLintptr>(dirtyBegin_),
                            static_cast<GLsizeiptr>(transferred), bytes_->data() + dirtyBegin_);
            check("glBufferSubData");
        }
        dirtyBegin_ = dirtyEnd_ = 0;
        return transferred;
    }

    GLuint name() const { return name_; }
    std::size_t size() const { return bytes_->size(); }
    // Isolated correctness probes only; production never calls the blocking path.
    void waitFill() { if (fill_ && !pool_->wait(fill_)) throw std::runtime_error("CPU fill probe deadline exceeded"); }
    GeometrySlice slice() const {
        if (!bytes_->empty() && (!allocated_ || dirtyBegin_ != dirtyEnd_))
            throw std::logic_error("Geometry allocation is not ready");
        return pooled_ && pool_ ? slice_ : GeometrySlice{0, name_, 0, bytes_->size(), revision_};
    }

    // Purpose: release a GPU allocation without discarding recoverable CPU bytes.
    // Invocation: render owner evicts tile or tears down its still-current context.
    // Contract: never call with a different context current; contextLost is the
    // separate path after actual context loss. Managed names/ranges retire behind
    // the frame fence; standalone current buffers retain their immediate-delete API.
    // Next upload recreates the resource.
    // Verification: host deletion followed by recreation and exact readback.
    void release() {
        cancelFill();
        if (pool_) {
            if (pooled_) { if (slice_.length) pool_->retire(slice_); }
            else if (name_) pool_->retireDedicated(name_, dedicatedBytes_);
            contextLost(); return;
        }
        if (name_ != 0) {
            glDeleteBuffers(1, &name_);
            check("glDeleteBuffers");
        }
        contextLost();
    }

    // Purpose: invalidate a stale name after the owning context ceases to exist.
    // Invocation: confirmed EGL context loss/destruction, never transient absence.
    // Contract: no GL calls; preserve bytes and require full upload in new context.
    // Verification: host destroys/recreates EGL context before reupload/readback.
    void contextLost() {
        fill_.reset(); candidate_ = {}; // pool shutdown has joined writers before this path
        name_ = 0;
        slice_ = {}; dedicatedBytes_ = 0;
        allocated_ = false;
        dirtyBegin_ = 0;
        dirtyEnd_ = bytes_->size();
    }

private:
    void cancelFill() {
        if (fill_) { pool_->retire(candidate_); fill_.reset(); candidate_ = {}; }
    }
    static void check(const char* operation) {
        GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            throw std::runtime_error(std::string(operation) + " GLES error " + std::to_string(error));
        }
    }
    GLenum target_;
    GeometryPool* pool_ = nullptr;
    bool pooled_ = false, mapped_ = false;
    unsigned backend_ = 1;
    GeometrySlice candidate_;
    std::shared_ptr<GeometryWriter::Task> fill_;
    GeometrySlice slice_;
    std::size_t dedicatedBytes_ = 0;
    GLuint name_ = 0;
    bool allocated_ = false;
    std::uint64_t revision_ = 0;
    std::shared_ptr<std::vector<std::uint8_t>> bytes_ = std::make_shared<std::vector<std::uint8_t>>();
    std::size_t dirtyBegin_ = 0, dirtyEnd_ = 0;
};

}  // namespace iosmaps
