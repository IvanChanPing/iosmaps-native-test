#pragma once
#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace iosmaps {

// Purpose: Build 1 method 3 — upload dedicated geometry buffers on a worker thread
// that owns a second EGL context in the map context's share group.
// Invocation: GeometryPool starts it lazily on the GL thread (the map context must
// be current there); RetainedGpuBuffer submits immutable bytes and polls each task.
// Contract: the worker does glGenBuffers + glBufferData + glFenceSync + glFlush and
// publishes {name, fence} with release ordering. The GL thread adopts only after a
// zero-timeout glClientWaitSync reports the fence signalled, then binds the name
// fresh (VAOs are per-context and are built after adoption). Sync and buffer objects
// are shared across contexts in one share group (GLES 3.0 spec, chapter 5).
// Queue bound 32 tasks / 192 MiB like GeometryWriter. A task abandoned before it
// finishes is deleted by the worker in its own context. stop() must run before the
// map context is destroyed (EGLContextFactory.destroyContext); the worker then
// releases and destroys its own context, so the share group can die with the map.
// Worker setup/upload failures never throw on the GL thread: the task reports
// failed with a reason and the caller uploads the same bytes the current way.
// Verification: verify_shared_upload (host Mesa EGL, real separate thread) checks
// byte readback, draw parity, abandon-in-flight and stop-with-queued-work.
class SharedGeometryUploader {
public:
    struct Task {
        std::shared_ptr<const std::vector<std::uint8_t>> source;
        GLuint name = 0;
        GLsync fence = nullptr;
        std::string failure;              // empty = success
        std::atomic<bool> done{false};
        bool abandoned = false;           // guarded by the uploader mutex
        std::uint64_t nanos = 0, submittedNs = 0, finishedNs = 0;
        explicit Task(std::shared_ptr<const std::vector<std::uint8_t>> bytes) : source(std::move(bytes)) {}
    };
    ~SharedGeometryUploader() { stop(); }
    void setWake(std::function<bool()> wake) { wake_ = std::move(wake); }
    std::atomic<std::uint64_t> wakeErrors{0};
    const std::string& setup() const { return setup_; }

    // GL thread, map context current. Creates the worker context; false = method unavailable.
    bool start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) return context_ != EGL_NO_CONTEXT;
        started_ = true;
        display_ = eglGetCurrentDisplay();
        EGLContext main = eglGetCurrentContext();
        if (display_ == EGL_NO_DISPLAY || main == EGL_NO_CONTEXT) { setup_ = "no-current-context"; return false; }
        EGLint configId = 0;
        if (!eglQueryContext(display_, main, EGL_CONFIG_ID, &configId)) { setup_ = "query-config egl=" + hex(eglGetError()); return false; }
        const char* extensions = eglQueryString(display_, EGL_EXTENSIONS);
        const bool surfaceless = extensions && (std::string(" ") + extensions + " ").find(" EGL_KHR_surfaceless_context ") != std::string::npos;
        EGLConfig config = nullptr; EGLint count = 0;
        if (surfaceless) {
            const EGLint byId[] = {EGL_CONFIG_ID, configId, EGL_NONE};
            if (!eglChooseConfig(display_, byId, &config, 1, &count) || count < 1) { setup_ = "config-by-id egl=" + hex(eglGetError()); return false; }
        } else {
            const EGLint pbuffer[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40 /*ES3*/,
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
            if (!eglChooseConfig(display_, pbuffer, &config, 1, &count) || count < 1) { setup_ = "no-pbuffer-config egl=" + hex(eglGetError()); return false; }
            const EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
            surface_ = eglCreatePbufferSurface(display_, config, size);
            if (surface_ == EGL_NO_SURFACE) { setup_ = "pbuffer egl=" + hex(eglGetError()); return false; }
        }
        const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        context_ = eglCreateContext(display_, config, main, attributes);
        if (context_ == EGL_NO_CONTEXT) {
            setup_ = "create-shared egl=" + hex(eglGetError());
            if (surface_ != EGL_NO_SURFACE) { eglDestroySurface(display_, surface_); surface_ = EGL_NO_SURFACE; }
            return false;
        }
        setup_ = std::string(surfaceless ? "surfaceless" : "pbuffer") + " config=" + std::to_string(configId);
        thread_ = std::thread([this] { run(); });
        return true;
    }

    // GL thread. Null = saturated or stopped (caller defers; no physical shortage).
    std::shared_ptr<Task> submit(std::shared_ptr<const std::vector<std::uint8_t>> source) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || context_ == EGL_NO_CONTEXT || count_ >= 32 || source->size() > (192U << 20) - bytes_) return {};
        auto task = std::make_shared<Task>(std::move(source));
        task->submittedNs = now();
        queue_.push_back(task); ++count_; bytes_ += task->source->size(); ++submitted;
        condition_.notify_one(); return task;
    }

    // True while the worker can take work (started, not stopped); false = use another method.
    bool accepting() {
        std::lock_guard<std::mutex> lock(mutex_);
        return !stopping_ && context_ != EGL_NO_CONTEXT;
    }
    // GL thread (map context current). Finished tasks are deleted here; in-flight ones
    // are deleted by the worker in its own context when it reaches them.
    void abandon(const std::shared_ptr<Task>& task) {
        if (!task) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!task->done.load(std::memory_order_acquire)) { task->abandoned = true; return; }
        }
        if (task->fence) glDeleteSync(task->fence);
        if (task->name) glDeleteBuffers(1, &task->name);
        task->fence = nullptr; task->name = 0;
    }
    // Correctness probes only; normal frames inspect Task::done without waiting.
    bool wait(const std::shared_ptr<Task>& task) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, std::chrono::seconds(2), [&] { return task->done.load(std::memory_order_acquire); });
    }
    void stop() {
        { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; }
        condition_.notify_all();
        if (thread_.joinable()) thread_.join();
        if (!thread_.joinable() && !destroyed_ && display_ != EGL_NO_DISPLAY) {
            // Worker never ran (or already released current): destroy from here.
            if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
            if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
            context_ = EGL_NO_CONTEXT; surface_ = EGL_NO_SURFACE; destroyed_ = true;
        }
    }
    std::uint64_t submitted = 0;
    std::atomic<std::uint64_t> failures{0}, uploadedBytes{0}, workerNanos{0};

private:
    static std::uint64_t now() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static std::string hex(EGLint value) { char text[16]; std::snprintf(text, sizeof text, "0x%x", value); return text; }
    void finish(const std::shared_ptr<Task>& task) {
        bool abandoned;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --count_; bytes_ -= task->source->size();
            abandoned = task->abandoned;
            task->finishedNs = now();
            if (!task->failure.empty()) ++failures;
            if (!abandoned) task->done.store(true, std::memory_order_release);
        }
        if (abandoned) {
            if (task->fence) glDeleteSync(task->fence);
            if (task->name) glDeleteBuffers(1, &task->name);
            task->fence = nullptr; task->name = 0;
            std::lock_guard<std::mutex> lock(mutex_);
            task->done.store(true, std::memory_order_release);
        }
        condition_.notify_all();
        if (!abandoned && wake_ && !wake_()) ++wakeErrors;
    }
    void run() {
        const bool current = eglMakeCurrent(display_, surface_, surface_, context_) == EGL_TRUE;
        const std::string currentError = current ? std::string() : "worker-make-current egl=" + hex(eglGetError());
        for (;;) {
            std::shared_ptr<Task> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) break;
                task = queue_.front(); queue_.pop_front();
                if (stopping_) task->failure = "stopped";
            }
            if (task->failure.empty() && !current) task->failure = currentError;
            if (task->failure.empty()) {
                const auto start = now();
                glGenBuffers(1, &task->name);
                glBindBuffer(GL_COPY_WRITE_BUFFER, task->name);
                glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(task->source->size()), task->source->data(), GL_STATIC_DRAW);
                GLenum error = glGetError();
                if (error == GL_NO_ERROR) {
                    task->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                    error = glGetError();
                    if (!task->fence && error == GL_NO_ERROR) error = GL_INVALID_OPERATION;
                }
                glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
                glFlush();   // the fence must reach the GPU before another context waits on it
                if (error != GL_NO_ERROR) {
                    if (task->fence) glDeleteSync(task->fence);
                    if (task->name) glDeleteBuffers(1, &task->name);
                    task->fence = nullptr; task->name = 0;
                    task->failure = "worker-upload gl=" + std::to_string(error);
                } else uploadedBytes += task->source->size();
                task->nanos = now() - start; workerNanos += task->nanos;
            }
            finish(task);
        }
        if (current) {
            glFinish();   // nothing of ours left executing before the context goes away
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
        if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
        context_ = EGL_NO_CONTEXT; surface_ = EGL_NO_SURFACE; destroyed_ = true;
        eglReleaseThread();
    }
    std::mutex mutex_;
    std::condition_variable condition_;
    std::thread thread_;
    std::deque<std::shared_ptr<Task>> queue_;
    std::size_t count_ = 0, bytes_ = 0;
    bool started_ = false, stopping_ = false, destroyed_ = false;
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;
    std::string setup_ = "not-started";
    std::function<bool()> wake_;
};

} // namespace iosmaps
