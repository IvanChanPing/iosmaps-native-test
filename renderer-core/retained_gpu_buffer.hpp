#pragma once

#include <GLES3/gl3.h>
#include "shade_diagnostics.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace iosmaps {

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
    explicit RetainedGpuBuffer(GLenum target) : target_(target) {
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
        if (bytes.size() != bytes_.size()) allocated_ = false;
        bytes_ = std::move(bytes);
        dirtyBegin_ = 0;
        dirtyEnd_ = bytes_.size();
    }

    // Purpose: retain the union of explicitly changed byte ranges until upload.
    // Invocation: owning render thread; source must contain count accessible bytes.
    // Contract: reject bounds/null errors before mutation; empty update is a no-op.
    // Verification: real-data range replacement and bounds check in host verifier.
    void update(std::size_t offset, const std::uint8_t* source, std::size_t count) {
        if (offset > bytes_.size() || count > bytes_.size() - offset) {
            throw std::out_of_range("Tile buffer update exceeds content");
        }
        if (count == 0) return;
        if (source == nullptr) throw std::invalid_argument("Missing tile buffer bytes");
        std::copy_n(source, count, bytes_.begin() + offset);
        dirtyBegin_ = dirtyBegin_ == dirtyEnd_ ? offset : std::min(dirtyBegin_, offset);
        dirtyEnd_ = std::max(dirtyEnd_, offset + count);
    }

    // Purpose: prepare a missing GPU resource or transfer only the dirty range.
    // Invocation: before drawing on the resource's current owning GLES context.
    // Contract: returns bytes transferred; clean reuse performs no GLES calls.
    // Errors throw without clearing dirtiness. The caller handles/report errors;
    // this class never substitutes an empty success or silently retries.
    // Verification: readback after initial/range/resize/context-recreation uploads.
    std::size_t upload() {
        if (bytes_.empty()) return 0;
        if (allocated_ && dirtyBegin_ == dirtyEnd_) return 0;
        if (name_ == 0) {
            glGenBuffers(1, &name_);
            check("glGenBuffers");
        }
        glBindBuffer(target_, name_);
        check("glBindBuffer");
        std::size_t transferred;
        if (!allocated_) {
            glBufferData(target_, static_cast<GLsizeiptr>(bytes_.size()), bytes_.data(), GL_STATIC_DRAW);
            check("glBufferData");
            allocated_ = true;
            transferred = bytes_.size();
        } else {
            transferred = dirtyEnd_ - dirtyBegin_;
            glBufferSubData(target_, static_cast<GLintptr>(dirtyBegin_),
                            static_cast<GLsizeiptr>(transferred), bytes_.data() + dirtyBegin_);
            check("glBufferSubData");
        }
        dirtyBegin_ = dirtyEnd_ = 0;
        return transferred;
    }

    GLuint name() const { return name_; }
    std::size_t size() const { return bytes_.size(); }
    // Purpose: fit retained 3D caster bounds without a GPU readback or a second copy.
    // Invocation: shadow collection on the GL owner. Contract: read-only until replace;
    // caller caches the derived bounds. Verification: real-tile shadow host probe.
    const std::vector<std::uint8_t>& data() const { return bytes_; }

    // Purpose: release a GPU allocation without discarding recoverable CPU bytes.
    // Invocation: render owner evicts tile or tears down its still-current context.
    // Contract: never call with a different context current; contextLost is the
    // separate path after actual context loss. Next upload recreates the resource.
    // Verification: host deletion followed by recreation and exact readback.
    void release() {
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
        name_ = 0;
        allocated_ = false;
        dirtyBegin_ = 0;
        dirtyEnd_ = bytes_.size();
    }

private:
    static void check(const char* operation) {
        // Purpose/invocation: keep pass-probed errors visible at this original check.
        // Contract: same exception/dirtiness semantics; no observer means raw GL.
        // Verification: optional-failure and retained-buffer host checks.
        GLenum error = ShadeDiagnostics::renderError();
        if (error != GL_NO_ERROR) {
            throw std::runtime_error(std::string(operation) + " GLES error " + std::to_string(error));
        }
    }
    GLenum target_;
    GLuint name_ = 0;
    bool allocated_ = false;
    std::vector<std::uint8_t> bytes_;
    std::size_t dirtyBegin_ = 0, dirtyEnd_ = 0;
};

}  // namespace iosmaps
