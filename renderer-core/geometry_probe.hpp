#pragma once
#include "tile_gpu_renderer.hpp"

namespace iosmaps {

// Purpose: isolate a method-1 smoke draw from the visible renderer and its shadows.
// Invocation: once per actual app context before advertising ordinary-pool eligibility.
// Contract: separate single-sample color/depth/stencil FBO, scratch renderer/VAOs,
// both fill variants, nonzero vertex/index bases, exact byte/pixel readback. Restore
// every touched GL binding and fixed-function state on every exit. No texture state
// is changed. Correctness readback happens here, never in measured frame uploads.
// The smoke draw defaults to 4 pixels; real-data parity callers supply a larger
// target so narrow triangles cover sample centers without changing source XY.
// Verification: host probe and explicit before/after state assertions.
class GeometryProbeTarget {
public:
    explicit GeometryProbeTarget(GLsizei extent = 4) {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_); glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer_); glGetIntegerv(GL_CURRENT_PROGRAM, &program_);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao_); glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_);
        glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &write_); glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &copyRead_);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer_); glGetIntegerv(GL_PACK_ALIGNMENT, &packAlignment_);
        glGetIntegerv(GL_VIEWPORT, viewport_); glGetBooleanv(GL_COLOR_WRITEMASK, colorMask_);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask_); glGetFloatv(GL_COLOR_CLEAR_VALUE, clearColor_);
        glGetFloatv(GL_DEPTH_CLEAR_VALUE, &clearDepth_); glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &clearStencil_);
        glGetIntegerv(GL_BLEND_SRC_RGB, &blend_[0]); glGetIntegerv(GL_BLEND_DST_RGB, &blend_[1]);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_[2]); glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_[3]);
        for (int i = 0; i < 9; ++i) enabled_[i] = glIsEnabled(enables_[i]);
        glGetIntegerv(GL_STENCIL_WRITEMASK, &stencilMask_[0]); glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencilMask_[1]);
        glGenFramebuffers(1, &fbo_); glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glGenRenderbuffers(1, &color_); glBindRenderbuffer(GL_RENDERBUFFER, color_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, extent, extent);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color_);
        glGenRenderbuffers(1, &depth_); glBindRenderbuffer(GL_RENDERBUFFER, depth_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, extent, extent);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth_);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0); glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glDisable(GL_DITHER); glDisable(GL_RASTERIZER_DISCARD); glDisable(GL_SAMPLE_COVERAGE);
        glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    }
    ~GeometryProbeTarget() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_); glBindFramebuffer(GL_READ_FRAMEBUFFER, read_);
        glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer_); glUseProgram(program_); glBindVertexArray(vao_);
        glBindBuffer(GL_ARRAY_BUFFER, array_); glBindBuffer(GL_COPY_WRITE_BUFFER, write_);
        glBindBuffer(GL_COPY_READ_BUFFER, copyRead_); glBindBuffer(GL_PIXEL_PACK_BUFFER, packBuffer_);
        glPixelStorei(GL_PACK_ALIGNMENT, packAlignment_); glViewport(viewport_[0], viewport_[1], viewport_[2], viewport_[3]);
        glColorMask(colorMask_[0], colorMask_[1], colorMask_[2], colorMask_[3]); glDepthMask(depthMask_);
        glClearColor(clearColor_[0], clearColor_[1], clearColor_[2], clearColor_[3]);
        glClearDepthf(clearDepth_); glClearStencil(clearStencil_);
        glBlendFuncSeparate(blend_[0], blend_[1], blend_[2], blend_[3]);
        glStencilMaskSeparate(GL_FRONT, stencilMask_[0]); glStencilMaskSeparate(GL_BACK, stencilMask_[1]);
        for (int i = 0; i < 9; ++i) { if (enabled_[i]) glEnable(enables_[i]); else glDisable(enables_[i]); }
        glDeleteFramebuffers(1, &fbo_); glDeleteRenderbuffers(1, &color_); glDeleteRenderbuffers(1, &depth_);
    }
    bool complete() const { return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE; }
    std::array<std::uint8_t, 4> pixel() const {
        std::array<std::uint8_t, 4> value{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, value.data());
        return value;
    }
private:
    GLuint fbo_ = 0, color_ = 0, depth_ = 0;
    GLint draw_, read_, renderbuffer_, program_, vao_, array_, write_, copyRead_, packBuffer_, packAlignment_;
    GLint viewport_[4], blend_[4], stencilMask_[2], clearStencil_;
    GLboolean colorMask_[4], depthMask_, enabled_[9];
    GLfloat clearColor_[4], clearDepth_;
    const GLenum enables_[9] = {GL_SCISSOR_TEST, GL_DEPTH_TEST, GL_CULL_FACE, GL_BLEND,
        GL_STENCIL_TEST, GL_DITHER, GL_RASTERIZER_DISCARD, GL_SAMPLE_COVERAGE, GL_SAMPLE_ALPHA_TO_COVERAGE};
};

// Purpose: the same isolated smoke draw for every Build 1 method, returning "ok" or the
// first failing step (extension, AHB import operation, shared-context setup/fallback,
// zero base, bytes, pixel). Methods 3/4 additionally require the descriptor to report
// the method itself, so a silent fallback to current storage cannot pass as method 3.
// Invocation: onSurfaceCreated (JNI probeGeometry) and host verifiers.
inline std::string probeGeometry(unsigned method = 1) {
    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const std::string gl = std::string(" ") + (extensions ? extensions : "") + " ";
    if ((method == 2 || method == 4) && (gl.find(" GL_EXT_buffer_storage ") == std::string::npos
            || !eglGetProcAddress("glBufferStorageEXT"))) return "no-GL_EXT_buffer_storage";
    if (method == 4) {
        if (gl.find(" GL_EXT_external_buffer ") == std::string::npos) return "no-GL_EXT_external_buffer";
        const char* egl = eglQueryString(eglGetCurrentDisplay(), EGL_EXTENSIONS);
        if (!egl || (std::string(" ") + egl + " ").find(" EGL_ANDROID_get_native_client_buffer ") == std::string::npos)
            return "no-EGL_ANDROID_get_native_client_buffer";
    }
    GeometryProbeTarget target;
    if (!target.complete()) return "probe-target-incomplete";
    TileGpuRenderer scratch;
    try {
        const float xy[] = {0, 0, 1, 0, 0, 1};
        std::vector<std::uint8_t> bytes(36, 0);
        for (int i = 0; i < 3; ++i) std::memcpy(bytes.data() + i * 12, xy + i * 2, 8);
        const float clip[] = {0, 0, 1, 1}, stripe[] = {0, 0, 0, 0};
        for (bool mapped : {false, true}) {
            scratch.setGeometryMethod(method, mapped);
            auto padding = scratch.add(bytes, {}, false, false); scratch.waitGeometry(padding);
            const std::uint16_t indices[] = {0, 1, 2};
            std::vector<std::uint8_t> elements(sizeof(indices)); std::memcpy(elements.data(), indices, sizeof(indices));
            auto id = scratch.add(bytes, elements, false, false); scratch.waitGeometry(id);
            const auto a = scratch.allocation(id);
            if (method == 3) {
                if (a.vertices.backend != 3 || a.indices.backend != 3) {
                    const auto why = "shared-fallback " + scratch.sharedGeometrySetup() + " " + scratch.sharedGeometryFailure(id);
                    scratch.release(true); return why;
                }
            } else if (!a.vertices.offset || !a.indices.offset) { scratch.release(true); return "zero-base"; }
            glBindBuffer(GL_COPY_READ_BUFFER, a.vertices.name);
            GLuint readback = 0;
            if (method == 2 || method == 4) {
                // Correctness only: persistent write-only mapping stays untouched.
                glGenBuffers(1, &readback); glBindBuffer(GL_COPY_WRITE_BUFFER, readback);
                glBufferData(GL_COPY_WRITE_BUFFER, a.vertices.length, nullptr, GL_STREAM_READ);
                glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, a.vertices.offset, 0, a.vertices.length);
                glBindBuffer(GL_COPY_READ_BUFFER, readback);
            }
            const void* p = glMapBufferRange(GL_COPY_READ_BUFFER, readback ? 0 : a.vertices.offset, a.vertices.length, GL_MAP_READ_BIT);
            if (!p) { if (readback) glDeleteBuffers(1, &readback); scratch.release(true); return "readback-map"; }
            const bool equal = std::memcmp(p, bytes.data(), bytes.size()) == 0;
            const bool unmapped = glUnmapBuffer(GL_COPY_READ_BUFFER);
            if (readback) glDeleteBuffers(1, &readback);
            scratch.begin(4, 4); scratch.draw(id, 0, 4, 4, clip, 0, 0xff276fc0, stripe, true);
            const auto pixel = target.pixel();
            if (!equal || !unmapped || pixel != std::array<std::uint8_t,4>{39,111,192,255} || glGetError() != GL_NO_ERROR) {
                const std::string why = !equal ? "bytes-differ" : !unmapped ? "unmap-invalid"
                    : pixel != std::array<std::uint8_t,4>{39,111,192,255} ? "pixel-differ" : "gl-error";
                scratch.release(true); return why;
            }
            scratch.remove(id); scratch.remove(padding); scratch.finishGeometryFrame();
        }
        scratch.release(true); return "ok";
    } catch (...) { scratch.release(true); throw; }
}
} // namespace iosmaps

namespace iosmaps {
inline bool probeOrdinaryGeometry(unsigned method = 1) { return probeGeometry(method) == "ok"; }
}
