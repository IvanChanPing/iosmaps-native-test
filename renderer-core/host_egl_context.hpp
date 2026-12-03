#pragma once
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdexcept>
#include <vector>

namespace iosmaps::test {
inline void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
// Purpose: share the real-driver EGL owner between buffer and drawing acceptance.
// Invocation: host verifiers only; never included in the Android library.
// Contract: highest supported MSAA RGBA8/stencil8 pbuffer; all contexts unshared.
// Synchronous recreation destroys the previous authority before returning a new one.
// Verification: original buffer tests plus real tile mesh framebuffer translation.
struct Context {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    EGLConfig config = nullptr;
    explicit Context(int width = 1, int height = 1) {
        display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        require(display != EGL_NO_DISPLAY, "No surfaceless EGL display");
        require(eglInitialize(display, nullptr, nullptr), "EGL initialization failed");
        require(eglBindAPI(EGL_OPENGL_ES_API), "GLES binding failed");
        const EGLint attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_STENCIL_SIZE, 8,
            EGL_DEPTH_SIZE, 16, EGL_NONE};   // depth: 3D buildings pass (2026-12-01)
        EGLint count = 0;
        require(eglChooseConfig(display, attributes, nullptr, 0, &count) && count > 0, "No GLES3 configs");
        std::vector<EGLConfig> configs(static_cast<std::size_t>(count));
        require(eglChooseConfig(display, attributes, configs.data(), count, &count), "Config enumeration failed");
        EGLint most = -1;
        for (EGLint i = 0; i < count; ++i) {
            EGLint samples = 0;
            require(eglGetConfigAttrib(display, configs[i], EGL_SAMPLES, &samples), "Cannot read sample count");
            if (samples > most) { most = samples; config = configs[i]; }
        }
        require(most > 0, "No multisampled stencil context");
        const EGLint size[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
        surface = eglCreatePbufferSurface(display, config, size);
        require(surface != EGL_NO_SURFACE, "No pbuffer surface");
        create();
    }
    void create() {
        const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
        require(context != EGL_NO_CONTEXT, "No GLES3 context");
        require(eglMakeCurrent(display, surface, surface, context), "Cannot make context current");
    }
    void recreate() {
        require(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "Cannot unbind");
        require(eglDestroyContext(display, context), "Cannot destroy old context");
        context = EGL_NO_CONTEXT;
        create();
    }
    ~Context() {
        if (display != EGL_NO_DISPLAY) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            eglTerminate(display);
        }
    }
};
}
