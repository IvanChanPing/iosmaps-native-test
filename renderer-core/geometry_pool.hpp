#pragma once

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <EGL/egl.h>
#include "geometry_writer.hpp"
#include "shared_geometry_uploader.hpp"
#if defined(__ANDROID__)
#include <EGL/eglext.h>
#include <android/hardware_buffer.h>
#endif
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

// Purpose: retain a submitted resource until its CPU publication, not report failure.
// Invocation: render-owner zero-wait upload polling. Contract: never triggers fallback
// or removes the item. Verification: asynchronous adoption/cancellation host checks.
class GeometryPending : public std::runtime_error {
public:
    GeometryPending() : std::runtime_error("geometry-fill-pending") {}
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
// Persistent slabs use matching coherent storage/map flags and a bounded CPU writer.
// Retired CPU leases wait for publication before entering the GPU fence batch;
// stopWriters must precede EGL context destruction, including no-current teardown.
// Small new slabs may use the remaining counted capacity below preferred slab size.
// Physical rejection records the largest shortage for the post-draw eviction sweep;
// CPU queue saturation has no physical shortage and must not evict GPU residents.
class GeometryPool {
public:
    explicit GeometryPool(std::size_t limit = 192U << 20, std::size_t slab = 1U << 20)
        : limit_(limit), slabSize_(slab) {}
    GeometryPool(const GeometryPool&) = delete;
    GeometryPool& operator=(const GeometryPool&) = delete;
    struct Stats {
        std::size_t committed = 0, live = 0, retired = 0;
        std::uint64_t allocations = 0, updates = 0, maps = 0, unmaps = 0, reuses = 0;
        std::uint64_t copiedBytes = 0, workerNanos = 0, submitted = 0, capacityDefers = 0;
        std::size_t capacityShortfall = 0;
        std::uint64_t sharedSubmitted = 0, sharedAdopted = 0, sharedFailures = 0, hardwareSlabs = 0;
        GLenum waitError = GL_NO_ERROR;
    } stats;

    GeometrySlice allocate(std::size_t bytes, unsigned backend = 1) {
        if (backend != 1 && backend != 2 && backend != 4) throw std::invalid_argument("Invalid slab backend");
        if (bytes == 0) return {backend, 0, 0, 0, ++revision_};
        if (bytes > limit_ || bytes > static_cast<std::size_t>(PTRDIFF_MAX) - 15) throw GeometryDeferred();
        const auto size = align(bytes);
        for (auto& slab : slabs_) if (slab.backend == backend) for (auto range = slab.free.begin(); range != slab.free.end(); ++range) {
            if (range->second < size) continue;
            const auto base = range->first, remaining = range->second - size;
            slab.free.erase(range);
            if (remaining) slab.free.emplace(base + size, remaining);
            stats.live += bytes; ++stats.reuses;
            return {backend, slab.name, base, bytes, ++revision_};
        }
        // A slab's preferred growth is not a minimum admission size. Reclaim
        // empty stores first, then let small jobs use the counted budget tail.
        requireCapacity(size);
        const auto capacity = std::max(size, std::min(slabSize_, limit_ - stats.committed));
        GLuint name = 0;
        glGenBuffers(1, &name); glBindBuffer(GL_COPY_WRITE_BUFFER, name);
        GLenum error = glGetError();
        const char* operation = "slab-create";
        void* pointer = nullptr;
        void* hardware = nullptr;
        if (error == GL_NO_ERROR && backend == 4) {
            // Method 4: the slab's storage is an AHardwareBuffer BLOB imported with
            // GL_EXT_external_buffer, then mapped persistent/coherent exactly like method 2,
            // so the same CPU writer and offset code fill it. Any step failing names itself.
            operation = importHardware(capacity, &hardware, &pointer, error);
        } else if (error == GL_NO_ERROR && backend == 2) {
            auto storage = reinterpret_cast<PFNGLBUFFERSTORAGEEXTPROC>(eglGetProcAddress("glBufferStorageEXT"));
            if (!storage) { glDeleteBuffers(1, &name); throw std::runtime_error("persistent storage function unavailable"); }
            constexpr GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
            storage(GL_COPY_WRITE_BUFFER, capacity, nullptr, flags);
            error = glGetError(); operation = "persistent-storage";
            if (error == GL_NO_ERROR) {
                pointer = glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, capacity, flags); ++stats.maps;
                error = glGetError(); operation = "persistent-map";
            }
        } else if (error == GL_NO_ERROR) {
            glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(capacity), nullptr, GL_STATIC_DRAW);
            error = glGetError(); operation = "ordinary-storage";
        }
        if (!name || error != GL_NO_ERROR || ((backend == 2 || backend == 4) && !pointer)) {
            if (pointer) glUnmapBuffer(GL_COPY_WRITE_BUFFER);
            if (name) glDeleteBuffers(1, &name);
            releaseHardware(hardware);
            throw std::runtime_error(std::string(operation) + " GLES error " + std::to_string(error));
        }
        Slab slab{name, capacity, {}, backend, pointer, hardware};
        if (hardware) ++stats.hardwareSlabs;
        if (capacity > size) slab.free.emplace(size, capacity - size);
        slabs_.push_back(std::move(slab));
        stats.committed += capacity; stats.live += bytes; ++stats.allocations;
        return {backend, name, 0, bytes, ++revision_};
    }

    // Purpose: copy once into the final persistent destination, off the GL thread.
    // Invocation: RetainedGpuBuffer after reservation, before any ready descriptor.
    // Contract: immutable source shared without another staging copy; one task per
    // slice revision. Stats publish on GL after the worker's acquire completion.
    // Verification: byte/render parity and no normal-frame data/subdata updates.
    std::shared_ptr<GeometryWriter::Task> submit(const GeometrySlice& slice,
            std::shared_ptr<const std::vector<std::uint8_t>> bytes) {
        auto& slab = find(slice.name);
        if ((slice.backend != 2 && slice.backend != 4) || !slab.pointer || bytes->size() != slice.length
                || slice.offset > slab.capacity || slice.length > slab.capacity - slice.offset)
            throw std::invalid_argument("Invalid persistent fill range");
        // Reserve tracking before starting the write: a tracking allocation failure
        // must never let rollback recycle a pointer already handed to the worker.
        auto entry = tasks_.emplace(slice.revision, nullptr).first;
        std::shared_ptr<GeometryWriter::Task> task;
        try { task = writer_.submit(std::move(bytes), static_cast<std::uint8_t*>(slab.pointer) + slice.offset); }
        catch (...) { tasks_.erase(entry); throw; }
        if (!task) { tasks_.erase(entry); throw GeometryDeferred(); }
        entry->second = task; ++stats.submitted;
        return task;
    }
    bool wait(const std::shared_ptr<GeometryWriter::Task>& task) { return writer_.wait(task); }
    void stopWriters() { writer_.stop(); shared_.stop(); }
    void setWake(std::function<bool()> wake) { shared_.setWake(wake); writer_.setWake(std::move(wake)); }
    std::uint64_t wakeErrors() const { return writer_.wakeErrors.load() + shared_.wakeErrors.load(); }

    // Purpose: method 3 shared-context uploads, charged like dedicated method-0 stores.
    // Invocation: RetainedGpuBuffer backend 3 on the GL thread (map context current).
    // Contract: submitShared reserves the physical bytes first (may throw GeometryDeferred);
    // a null task means the worker queue is saturated: the reservation is undone and the
    // caller stays pending without physical pressure. pollShared never waits: Pending,
    // Ready (fence signalled, sync deleted, name owned by the caller) or Failed (the
    // caller uploads the same bytes the current way and the failure is counted).
    // Verification: verify_shared_upload host checks; Adreno behaviour in the phone run.
    enum class SharedState { Pending, Ready, Failed };
    std::shared_ptr<SharedGeometryUploader::Task> submitShared(std::shared_ptr<const std::vector<std::uint8_t>> bytes) {
        const auto size = bytes->size();
        reserveDedicated(size);
        std::shared_ptr<SharedGeometryUploader::Task> task;
        try { if (shared_.start()) task = shared_.submit(std::move(bytes)); }
        catch (...) { stats.committed -= size; stats.live -= size; throw; }
        if (!task) {
            stats.committed -= size; stats.live -= size;
            if (!shared_.accepting()) {   // setup failed or stopped: caller uploads the current way
                ++stats.sharedFailures;
                throw std::runtime_error("shared-context unavailable: " + shared_.setup());
            }
            throw GeometryDeferred();   // queue saturation only; capacityShortfall untouched
        }
        ++stats.sharedSubmitted;
        return task;
    }
    SharedState pollShared(const std::shared_ptr<SharedGeometryUploader::Task>& task) {
        if (!task->done.load(std::memory_order_acquire)) return SharedState::Pending;
        if (!task->failure.empty()) { stats.committed -= task->source->size(); stats.live -= task->source->size(); ++stats.sharedFailures; return SharedState::Failed; }
        const auto status = glClientWaitSync(task->fence, 0, 0);
        if (status == GL_TIMEOUT_EXPIRED) return SharedState::Pending;
        glDeleteSync(task->fence); task->fence = nullptr;
        if (status == GL_WAIT_FAILED) {
            task->failure = "client-wait gl=" + std::to_string(glGetError());
            glDeleteBuffers(1, &task->name); task->name = 0;
            stats.committed -= task->source->size(); stats.live -= task->source->size(); ++stats.sharedFailures;
            return SharedState::Failed;
        }
        stats.copiedBytes += task->source->size(); stats.workerNanos += task->nanos; ++stats.sharedAdopted;
        return SharedState::Ready;
    }
    void abandonShared(const std::shared_ptr<SharedGeometryUploader::Task>& task) {
        if (!task) return;
        // Only unconsumed tasks reach here (a polled Ready/Failed task is no longer held),
        // so its reservation is always still charged.
        shared_.abandon(task);
        stats.committed -= task->source->size(); stats.live -= task->source->size();
    }
    bool waitShared(const std::shared_ptr<SharedGeometryUploader::Task>& task) { return shared_.wait(task); }
    const std::string& sharedSetup() const { return shared_.setup(); }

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
        if (tasks_.count(slice.revision)) cpuRetired_.push_back(slice);
        else pending_.push_back(slice);
        stats.live -= slice.length; stats.retired += slice.length;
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
        collectWriters();
        if (pending_.empty()) return;
        GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        const auto error = glGetError();
        batches_.push_back({fence, std::move(pending_), !fence || error != GL_NO_ERROR});
        pending_.clear();
        if (!fence || error != GL_NO_ERROR) stats.waitError = error ? error : GL_INVALID_OPERATION;
        glFlush();
    }
    bool poll() {
        collectWriters();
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
        return !tasks_.empty() || !pending_.empty() || std::any_of(batches_.begin(), batches_.end(), [](const Batch& batch) { return !batch.quarantined; });
    }
    void release(bool current) {
        stopWriters(); // also required before actual context destruction by the EGL factory
        if (current) {
            for (const auto& slab : slabs_) destroySlab(slab);
            for (const auto& slice : pending_) if (slice.backend == 0) glDeleteBuffers(1, &slice.name);
            for (const auto& batch : batches_) {
                for (const auto& slice : batch.slices) if (slice.backend == 0) glDeleteBuffers(1, &slice.name);
                if (batch.fence) glDeleteSync(batch.fence);
            }
        }
        slabs_.clear(); pending_.clear(); batches_.clear(); tasks_.clear(); cpuRetired_.clear(); stats = {};
    }

private:
    struct Slab { GLuint name; std::size_t capacity; std::map<std::size_t, std::size_t> free; unsigned backend; void* pointer; void* hardware; };
    struct Batch { GLsync fence; std::vector<GeometrySlice> slices; bool quarantined; };
    std::vector<Slab> slabs_;
    std::vector<GeometrySlice> pending_;
    std::vector<Batch> batches_;
    GeometryWriter writer_;
    SharedGeometryUploader shared_;   // declared after writer_: destroyed (joined) first
    std::map<std::uint64_t, std::shared_ptr<GeometryWriter::Task>> tasks_;
    std::vector<GeometrySlice> cpuRetired_;
    void collectWriters() {
        for (auto task = tasks_.begin(); task != tasks_.end();) {
            if (!task->second->done.load(std::memory_order_acquire)) { ++task; continue; }
            stats.copiedBytes += task->second->source->size(); stats.workerNanos += task->second->nanos;
            task = tasks_.erase(task);
        }
        for (auto slice = cpuRetired_.begin(); slice != cpuRetired_.end();) {
            if (tasks_.count(slice->revision)) { ++slice; continue; }
            pending_.push_back(*slice); slice = cpuRetired_.erase(slice);
        }
    }
    static void destroySlab(const Slab& slab) {
        if (slab.pointer) { glBindBuffer(GL_COPY_WRITE_BUFFER, slab.name); glUnmapBuffer(GL_COPY_WRITE_BUFFER); }
        glDeleteBuffers(1, &slab.name);
        releaseHardware(slab.hardware);   // after the GL name: the import no longer references it
    }
    static void releaseHardware(void* hardware) {
#if defined(__ANDROID__)
        if (hardware) AHardwareBuffer_release(static_cast<AHardwareBuffer*>(hardware));
#else
        (void) hardware;
#endif
    }
    // Purpose: method 4 slab storage. BLOB AHB (CPU_WRITE_OFTEN | GPU_DATA_BUFFER),
    // eglGetNativeClientBufferANDROID, glBufferStorageExternalEXT with the method-2
    // flags, then one persistent map. Returns the failing operation name; error is set
    // nonzero on any failure so the caller rolls back and the probe reports the step.
    static const char* importHardware(std::size_t capacity, void** hardware, void** pointer, GLenum& error) {
#if defined(__ANDROID__)
        auto client = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(eglGetProcAddress("eglGetNativeClientBufferANDROID"));
        auto external = reinterpret_cast<PFNGLBUFFERSTORAGEEXTERNALEXTPROC>(eglGetProcAddress("glBufferStorageExternalEXT"));
        if (!client || !external) { error = GL_INVALID_OPERATION; return "ahb-functions-unavailable"; }
        if (capacity > 0xffffffffu) { error = GL_INVALID_VALUE; return "ahb-too-large"; }
        AHardwareBuffer_Desc desc{};
        desc.width = static_cast<std::uint32_t>(capacity); desc.height = 1; desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
        AHardwareBuffer* buffer = nullptr;
        const int allocated = AHardwareBuffer_allocate(&desc, &buffer);
        if (allocated != 0 || !buffer) { error = static_cast<GLenum>(allocated ? allocated : -1); return "ahb-allocate"; }
        *hardware = buffer;
        EGLClientBuffer native = client(buffer);
        if (!native) { error = static_cast<GLenum>(eglGetError()); return "ahb-client-buffer"; }
        constexpr GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
        external(GL_COPY_WRITE_BUFFER, 0, static_cast<GLsizeiptr>(capacity), native, flags);
        error = glGetError();
        if (error != GL_NO_ERROR) return "ahb-import";
        *pointer = glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, static_cast<GLsizeiptr>(capacity), flags);
        error = glGetError();
        if (!*pointer && error == GL_NO_ERROR) error = GL_INVALID_OPERATION;
        return "ahb-map";
#else
        (void) capacity; (void) hardware; (void) pointer;
        error = GL_INVALID_OPERATION; return "ahb-not-android";
#endif
    }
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
                destroySlab(*slab); stats.committed -= slab->capacity; slab = slabs_.erase(slab);
            } else ++slab;
        }
        if (bytes > limit_ - stats.committed) {
            stats.capacityShortfall = std::max(stats.capacityShortfall, bytes - (limit_ - stats.committed));
            throw GeometryDeferred();
        }
    }
};

} // namespace iosmaps
