#define IOSMAPS_GEOMETRY_WRITER_TEST
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <stdexcept>
#include <cstdint>
#include <string>

namespace {
bool forceTimeout = false, forceWaitFailure = false, checkDraw = false;
GLsync observedFence = nullptr;
std::uintptr_t vertexBase = 0, indexBase = 0, instanceBase = 0;
// Purpose: identify the first failing family and originating driver operation.
// Invocation: host correctness harness only, never the app's measured draw loop.
// Contract: synchronous KHR messages supplement phase-local glGetError checks;
// no error is cleared without reporting it, and pixel mismatches name the byte.
// Verification: saved Step 3 failure must include method/family/variant/GL code.
std::string drawContext, driverError;
void GL_APIENTRY debugMessage(GLenum, GLenum type, GLuint, GLenum, GLsizei length,
                             const GLchar* message, const void*) {
    if (type == GL_DEBUG_TYPE_ERROR_KHR && driverError.empty()) driverError.assign(message, length);
}
void checkPhase(const char* phase) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR) throw std::runtime_error(drawContext + " phase=" + phase
        + " glGetError=" + std::to_string(error) + " operation=" + driverError);
    driverError.clear();
}
GLenum checkedWait(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    observedFence = sync;
    if (forceWaitFailure) return GL_WAIT_FAILED;
    if (forceTimeout) return GL_TIMEOUT_EXPIRED;
    return glClientWaitSync(sync, flags, timeout);
}
void vertexBinding() {
    void* pointer = nullptr; glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
    if (reinterpret_cast<std::uintptr_t>(pointer) != vertexBase) throw std::runtime_error("Vertex allocation base differs at draw");
}
void checkedArrays(GLenum mode, GLint first, GLsizei count) {
    if (checkDraw && mode == GL_TRIANGLES) vertexBinding();
    glDrawArrays(mode, first, count);
}
void checkedElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    if (checkDraw) {
        vertexBinding();
        if (reinterpret_cast<std::uintptr_t>(indices) != indexBase) throw std::runtime_error("Index allocation base differs at draw");
    }
    glDrawElements(mode, count, type, indices);
}
void checkedInstances(GLenum mode, GLint first, GLsizei count, GLsizei instances) {
    if (checkDraw) {
        vertexBinding();
        void* pointer = nullptr; glGetVertexAttribPointerv(3, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
        if (reinterpret_cast<std::uintptr_t>(pointer) != instanceBase) throw std::runtime_error("Instance allocation base differs at draw");
    }
    glDrawArraysInstanced(mode, first, count, instances);
}
}
#define glClientWaitSync checkedWait
#define glDrawArrays checkedArrays
#define glDrawElements checkedElements
#define glDrawArraysInstanced checkedInstances
#include "geometry_probe.hpp"
#undef glClientWaitSync
#undef glDrawArrays
#undef glDrawElements
#undef glDrawArraysInstanced
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>

// Purpose: correctness proof for pooled ordinary geometry using unchanged real XY.
// Invocation: verify_geometry_pool NORMALIZED_REAL_XY [more pools].
// Contract: XY positions exercise each native final layout; no claim that the
// original capture includes 3D models. Check actual draw-time attribute/index bases,
// byte and pixel equality, both ordinary fill variants and mixed physical storage.
// Fence injection controls only the readiness result, never replaces source data.
// Every building/tree pass ends before the next begin, matching the app caller.
// Offset coverage failures report allocation names/bases/lengths and the physical
// ledger so a new slab can be distinguished from an incorrectly reused range.
// Each family owns a fresh renderer and leading padding: retired earlier families
// must not push the target into an unpadded new slab and invalidate coverage setup.
// Repeated dirty updates retain old slices until a real completion fence signals;
// dedicated/pool bytes share one cap and context recreation restores retained data.
// Every parity draw must change at least one pixel from the clear color; matching
// empty frames are not evidence that the indexed/material/instanced geometry drew.
// Verification: checks fail on offset loss, early recycling, budget drift or state leaks.
int main(int argc, char** argv) {
    using iosmaps::test::require;
    if (argc < 2) return 2;
    try {
        iosmaps::test::Context context(4, 4);
        auto debug = reinterpret_cast<PFNGLDEBUGMESSAGECALLBACKKHRPROC>(eglGetProcAddress("glDebugMessageCallbackKHR"));
        if (debug) {
            glEnable(GL_DEBUG_OUTPUT_KHR); glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS_KHR);
            debug(debugMessage, nullptr);
        }
        glEnable(GL_SAMPLE_COVERAGE); glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        glDepthMask(GL_FALSE); glViewport(1, 2, 3, 4);
        require(iosmaps::probeOrdinaryGeometry(), "Ordinary pool smoke probe failed");
        require(iosmaps::probeOrdinaryGeometry(2), "Persistent pool smoke probe failed");
        GLint viewport[4]; glGetIntegerv(GL_VIEWPORT, viewport);
        GLboolean depthMask; glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
        require(viewport[0] == 1 && viewport[1] == 2 && viewport[2] == 3 && viewport[3] == 4
                && !depthMask && glIsEnabled(GL_SAMPLE_COVERAGE) && glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE), "Probe changed caller state");
        glDisable(GL_SAMPLE_COVERAGE); glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        std::size_t drawCases = 0, rangeCases = 0, reuseCases = 0, writerCases = 0, capacityCases = 0;
        for (int input = 1; input < argc; ++input) {
            std::ifstream file(argv[input], std::ios::binary);
            std::vector<std::uint8_t> xy((std::istreambuf_iterator<char>(file)), {});
            require(!xy.empty() && xy.size() % 8 == 0, "Missing real normalized XY pool");
            const auto aligned = (xy.size() + 15) & ~std::size_t(15);
            iosmaps::GeometryPool pool(aligned * 3, aligned * 3);
            auto a = pool.allocate(xy.size()), b = pool.allocate(xy.size()), c = pool.allocate(xy.size());
            pool.fill(a, xy.data(), false); pool.fill(b, xy.data(), true); pool.fill(c, xy.data(), false);
            require(a.offset == 0 && b.offset == aligned && c.offset == aligned * 2, "Allocator offsets differ");
            const auto before = pool.stats.committed;
            pool.retire(a); pool.seal(); forceTimeout = true;
            require(pool.poll() && pool.stats.retired == xy.size(), "Timeout recycled bytes");
            bool full = false;
            try { pool.allocate(xy.size()); } catch (const iosmaps::GeometryDeferred&) { full = true; }
            require(full && pool.stats.committed == before, "Full slab exceeded budget");
            pool.retire(b); pool.seal(); forceTimeout = false; forceWaitFailure = true;
            pool.poll(); require(pool.stats.waitError != GL_NO_ERROR && pool.stats.retired == xy.size() * 2, "Wait error did not quarantine");
            forceWaitFailure = false;
            // Deliberate blocking wait exists only in this correctness harness.
            // Production polls always pass flags=0, timeout=0 and never expire by age.
            require(glClientWaitSync(observedFence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL) != GL_WAIT_FAILED,
                    "Host fence completion failed");
            glBindBuffer(GL_COPY_READ_BUFFER, c.name);
            const void* data = glMapBufferRange(GL_COPY_READ_BUFFER, c.offset, c.length, GL_MAP_READ_BIT);
            require(data && std::memcmp(data, xy.data(), xy.size()) == 0, "Live range overwritten");
            require(glUnmapBuffer(GL_COPY_READ_BUFFER), "Live range unmap failed");
            pool.release(true); ++rangeCases;

            iosmaps::GeometryPool stress(aligned * 4, aligned * 3);
            iosmaps::RetainedGpuBuffer current(GL_ARRAY_BUFFER, &stress);
            iosmaps::RetainedGpuBuffer pooled(GL_ARRAY_BUFFER, &stress, true, true);
            current.replace(xy); pooled.replace(xy);
            current.upload(); pooled.upload();
            const auto committed = stress.stats.committed;
            auto read = [&](const iosmaps::GeometrySlice& slice) {
                std::vector<std::uint8_t> bytes(slice.length);
                if (!slice.length) return bytes;
                glBindBuffer(GL_COPY_READ_BUFFER, slice.name);
                GLuint scratch = 0;
                if (slice.backend == 2) {
                    // Correctness-only readback copy; never used in measured uploads.
                    glGenBuffers(1, &scratch); glBindBuffer(GL_COPY_WRITE_BUFFER, scratch);
                    glBufferData(GL_COPY_WRITE_BUFFER, slice.length, nullptr, GL_STREAM_READ);
                    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, slice.offset, 0, slice.length);
                    glBindBuffer(GL_COPY_READ_BUFFER, scratch);
                }
                const void* mapped = glMapBufferRange(GL_COPY_READ_BUFFER, scratch ? 0 : slice.offset, slice.length, GL_MAP_READ_BIT);
                require(mapped != nullptr, "Slice readback mapping failed");
                std::memcpy(bytes.data(), mapped, slice.length);
                require(glUnmapBuffer(GL_COPY_READ_BUFFER), "Slice readback unmap failed");
                if (scratch) glDeleteBuffers(1, &scratch);
                return bytes;
            };
            // Purpose: reproduce the phone's sub-slab budget tail and prove that
            // capacity remains pending until actual fence reclamation, then recovers.
            // Invocation: first unchanged real XY pool, current/ordinary/persistent.
            // Contract: large payload repeats real source bytes, not a substitute
            // capture. No production blocking wait; test waits only after seal.
            // Verification: 16.3MB byte equality, no per-frame byte cap, tail slab,
            // strict cap and small-job recovery with no replacement native item.
            if (input == 1) for (unsigned backend = 0; backend < 3; ++backend) {
                constexpr std::size_t largeBytes = 16289376, limit = 24U << 20;
                std::vector<std::uint8_t> large(largeBytes);
                for (std::size_t offset = 0; offset < large.size(); ++offset) large[offset] = xy[offset % xy.size()];
                iosmaps::GeometryPool capacity(limit);
                iosmaps::RetainedGpuBuffer big(GL_ARRAY_BUFFER, &capacity, backend != 0, false, backend);
                big.replace(large);
                try { big.upload(); } catch (const iosmaps::GeometryPending&) { big.waitFill(); big.upload(); }
                require(read(big.slice()) == large && capacity.stats.committed <= limit,
                        "Oversize single job did not retain equal final bytes within physical cap");
                const auto fillerBytes = limit - capacity.stats.committed - 128;
                capacity.reserveDedicated(fillerBytes);
                GLuint filler = 0; glGenBuffers(1, &filler);
                glBindBuffer(GL_COPY_WRITE_BUFFER, filler); glBufferData(GL_COPY_WRITE_BUFFER, fillerBytes, nullptr, GL_STATIC_DRAW);
                iosmaps::RetainedGpuBuffer small(GL_ARRAY_BUFFER, &capacity, backend != 0, false, backend);
                std::vector<std::uint8_t> tiny(xy.begin(), xy.begin() + 96);
                small.replace(tiny);
                try { small.upload(); } catch (const iosmaps::GeometryPending&) { small.waitFill(); small.upload(); }
                require(read(small.slice()) == tiny && capacity.stats.committed <= limit,
                        "Small job rejected the available sub-slab tail");
                iosmaps::RetainedGpuBuffer deferred(GL_ARRAY_BUFFER, &capacity, backend != 0, false, backend);
                deferred.replace(xy);
                bool blocked = false;
                try { deferred.upload(); } catch (const iosmaps::GeometryDeferred&) { blocked = true; }
                require(blocked && capacity.stats.capacityShortfall > 0 && capacity.stats.committed <= limit,
                        "Physical saturation was not bounded pending pressure");
                capacity.retireDedicated(filler, fillerBytes); capacity.seal(); forceTimeout = true;
                blocked = false;
                try { deferred.upload(); } catch (const iosmaps::GeometryDeferred&) { blocked = true; }
                require(capacity.poll() && blocked, "Small job reused capacity before its retirement fence");
                forceTimeout = false;
                const auto ready = glClientWaitSync(observedFence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                require(ready == GL_ALREADY_SIGNALED || ready == GL_CONDITION_SATISFIED, "Capacity fence did not signal");
                capacity.poll();
                try { deferred.upload(); } catch (const iosmaps::GeometryPending&) { deferred.waitFill(); deferred.upload(); }
                require(read(deferred.slice()) == xy && read(big.slice()) == large && capacity.stats.committed <= limit,
                        "Deferred small job failed to recover without corrupting large resident");
                deferred.release(); small.release(); big.release(); capacity.release(true); ++capacityCases;
            }
            for (int cycle = 0; cycle < 60; ++cycle) {
                const auto old = pooled.slice();
                pooled.update(0, xy.data(), 8);
                require(pooled.upload() == xy.size(), "Pooled dirty update byte count differs");
                const auto fresh = pooled.slice();
                require(fresh.name != old.name || fresh.offset != old.offset, "Pooled update overwrote live storage");
                require(read(old) == xy && read(fresh) == xy && read(current.slice()) == xy,
                        "Mixed residency lost retained bytes");
                stress.seal(); forceTimeout = true;
                require(stress.poll() && stress.stats.retired == xy.size(), "Dirty range recycled before fence");
                forceTimeout = false;
                const auto status = glClientWaitSync(observedFence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                require(status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED, "Reuse fence did not complete");
                require(!stress.poll() && stress.stats.retired == 0 && stress.stats.live == xy.size() * 2
                        && stress.stats.committed == committed, "Reuse physical ledger drifted");
                require(pooled.upload() == 0 && current.upload() == 0, "Resident buffer reuploaded");
                ++reuseCases;
            }
            // Destroy the actual unshared context before invalidating old names.
            context.recreate(); current.contextLost(); pooled.contextLost(); stress.release(false);
            require(current.upload() == xy.size() && pooled.upload() == xy.size()
                    && read(current.slice()) == xy && read(pooled.slice()) == xy, "Mixed context restore differs");
            current.release(); pooled.release(); stress.release(true);

            // Purpose: prove a retired CPU lease cannot enter reusable GPU space
            // before publication, and shutdown joins before destroying its mapping.
            // Invocation: one deterministic gate per real input, host-only macro.
            // Contract: gate stalls before memcpy; no sleep, timing guess or GPU
            // wait controls CPU safety. stopWriters has no GL/current dependency.
            // Verification: byte parity after cancellation and actual EGL recreation.
            iosmaps::GeometryPool persistent(aligned * 3, aligned * 3);
            std::mutex gateMutex; std::condition_variable gate;
            bool entered = false, proceed = false;
            iosmaps::GeometryWriter::beforeCopy = [&] {
                std::unique_lock<std::mutex> lock(gateMutex);
                entered = true; gate.notify_all(); gate.wait(lock, [&] { return proceed; });
            };
            auto retired = persistent.allocate(xy.size(), 2);
            auto task = persistent.submit(retired, std::make_shared<const std::vector<std::uint8_t>>(xy));
            {
                std::unique_lock<std::mutex> lock(gateMutex);
                require(gate.wait_for(lock, std::chrono::seconds(1), [&] { return entered; }), "CPU gate did not start");
            }
            persistent.retire(retired); persistent.seal();
            auto live = persistent.allocate(xy.size(), 2);
            require(live.offset != retired.offset && persistent.stats.retired == xy.size()
                    && persistent.poll(), "CPU-pending range was recycled");
            {
                std::lock_guard<std::mutex> lock(gateMutex); proceed = true;
            }
            gate.notify_all();
            persistent.stopWriters(); // returns only after memcpy and wake callback finish
            require(task->done.load(std::memory_order_acquire) && read(retired) == xy,
                    "Shutdown returned before CPU publication");
            iosmaps::GeometryWriter::beforeCopy = {};
            persistent.discard(live); persistent.seal();
            persistent.release(true);
            context.recreate();
            {
                iosmaps::GeometryProbeTarget target;
                iosmaps::TileGpuRenderer restored;
                restored.setGeometryMethod(2);
                std::vector<std::uint8_t> rebuilt(xy.size() / 8 * 12, 0);
                for (std::size_t v = 0; v < xy.size() / 8; ++v)
                    std::memcpy(rebuilt.data() + v * 12, xy.data() + v * 8, 8);
                auto id = restored.add(rebuilt, {}, false, false); restored.waitGeometry(id);
                require(read(restored.allocation(id).vertices) == rebuilt, "Persistent source recreation differs");
                restored.release(true);
            }
            ++writerCases;

            const auto count = xy.size() / 8 / 3 * 3;
            auto layout = [&](std::size_t stride) {
                std::vector<std::uint8_t> bytes(count * stride, 0);
                for (std::size_t v = 0; v < count; ++v) std::memcpy(bytes.data() + v * stride, xy.data() + v * 8, 8);
                return bytes;
            };
            const auto flat = layout(12), detailed = layout(24);
            // Purpose: exercise the exact private-native-ID path used by JNI.
            // Invocation: one saturated renderer for each implemented method.
            // Contract: repeated polls keep the original ID, no failure/adoption
            // before retirement, and no new byte-array production after submit.
            // Verification: same ID becomes ready after the blocker fence signals.
            if (input == 1) for (unsigned backend = 0; backend < 3; ++backend) {
                iosmaps::TileGpuRenderer admission(2U << 20);
                admission.setGeometryMethod(backend);
                std::vector<std::uint8_t> blocker((2U << 20) / 12 * 12, 0);
                const auto resident = admission.add(std::move(blocker), {}, false, false);
                admission.waitGeometry(resident);
                const auto pending = admission.add(flat, {}, false, false);
                require(!admission.tryUpload(pending) && admission.takeGeometryShortfall() > 0,
                        "Native saturated job did not retain pending ID/shortfall");
                require(admission.takeGeometryShortfall() == 0, "Physical shortage repeated without new admission");
                for (int attempt = 0; attempt < 120; ++attempt)
                    require(!admission.tryUpload(pending), "Pending ID adopted at saturated capacity");
                admission.remove(resident); forceTimeout = true; admission.finishGeometryFrame();
                require(!admission.tryUpload(pending), "Native pending ID reused unfenced capacity");
                forceTimeout = false;
                const auto status = glClientWaitSync(observedFence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
                require(status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED, "Native pressure fence did not signal");
                admission.finishGeometryFrame(); admission.waitGeometry(pending);
                require(admission.allocation(pending).id == pending
                        && read(admission.allocation(pending).vertices) == flat,
                        "Original native pending ID did not recover equal bytes");
                admission.release(true); ++capacityCases;
            }
            // Purpose: exercise the emitter's packed layouts with real XY rather
            // than reinterpret float bits as shorts or collapse every instance.
            // Invocation: all legacy/terrain building and tree parity variants.
            // Contract: bldg142::put quantizes XY by 16384; terrain adds Z/base,
            // material ID and snorm8 normal. Native buildMesh emits 28-byte model
            // vertices; instances are separate yaw/XYZ-scale records (24/28 B).
            // Verification: byte parity, visible fragments and nonzero bases below.
            auto legacy = std::vector<std::uint8_t>(count * 12, 0);
            auto terrain = std::vector<std::uint8_t>(count * 32, 0);
            auto trees = layout(28);
            for (std::size_t v = 0; v < count; ++v) {
                float position[2]; std::memcpy(position, xy.data() + v * 8, 8);
                const std::int16_t packed[] = {
                    static_cast<std::int16_t>(std::lround(position[0] * 16384)),
                    static_cast<std::int16_t>(std::lround(position[1] * 16384))};
                std::memcpy(legacy.data() + v * 12, packed, 4);
                legacy[v * 12 + 8] = 216; legacy[v * 12 + 9] = 213; legacy[v * 12 + 10] = 207;
                std::memcpy(terrain.data() + v * 32, legacy.data() + v * 12, 12);
                const std::uint64_t material = (v / 3) % 2 + 1;
                std::memcpy(terrain.data() + v * 32 + 20, &material, 8);
                terrain[v * 32 + 30] = 127;
                trees[v * 28 + 14] = 127;
                trees[v * 28 + 16] = 64; trees[v * 28 + 17] = 160;
                trees[v * 28 + 18] = 64; trees[v * 28 + 19] = 255;
            }
            const float transform[] = {0, 0, 0, 1, 1, 1, 0};
            std::vector<std::uint8_t> instances24(24), instances28(28);
            std::memcpy(instances24.data(), transform, 24);
            std::memcpy(instances28.data(), transform, 28);
            // 4x4 has zero covered sample centers for real pool 06. Use the same
            // larger-target route as verify_tile_gpu_render, preserving all XY.
            constexpr int extent = 256;
            // Stencil winding and direct union intentionally differ on overlapping
            // opposite-winding triangles. Compare each method to its own draw mode.
            std::vector<std::vector<std::uint8_t>> reference(16);
            std::vector<std::vector<std::uint8_t>> referenceVertices(8), referenceIndices(8);
            for (int variant = 0; variant < 4; ++variant) {
                for (int family = 0; family < 8; ++family) {
                    iosmaps::GeometryProbeTarget target(extent);
                    require(target.complete(), "Parity FBO incomplete");
                    iosmaps::TileGpuRenderer renderer;
                    const auto method = variant == 3 ? 2 : variant ? 1 : 0;
                    renderer.setGeometryMethod(method, variant == 2);
                    auto padding = renderer.add(flat, {}, false, false); renderer.waitGeometry(padding);
                    drawContext = "input=" + std::string(argv[input]) + " method=" + std::to_string(method)
                        + " variant=" + std::to_string(variant) + " family=" + std::to_string(family);
                    checkPhase("before-family");
                    std::uint64_t id = 0, instances = 0;
                    if (family < 3) {
                        std::vector<std::uint8_t> indices;
                        if (family) {
                            indices.resize(count * (family == 2 ? 4 : 2));
                            for (std::uint32_t v = 0; v < count; ++v)
                                std::memcpy(indices.data() + v * (family == 2 ? 4 : 2), &v, family == 2 ? 4 : 2);
                        }
                        id = renderer.add(flat, indices, family == 2, false);
                    } else if (family == 3) id = renderer.addBuildings(legacy, false);
                    else if (family == 4) id = renderer.addBuildings(terrain, true);
                    else if (family == 5) id = renderer.addDetailed(detailed);
                    else {
                        id = renderer.addTreeMesh(trees, {});
                        instances = renderer.addTreeInstances(family == 6 ? instances24 : instances28, family == 7);
                        renderer.waitGeometry(instances); instanceBase = renderer.allocation(instances).vertices.offset;
                    }
                    renderer.waitGeometry(id);
                    const auto allocation = renderer.allocation(id);
                    vertexBase = allocation.vertices.offset; indexBase = allocation.indices.offset;
                    const auto& stats = renderer.geometryStats();
                    const auto allocationContext = drawContext + " vertex=" + std::to_string(allocation.vertices.name)
                        + "/" + std::to_string(vertexBase) + "/" + std::to_string(allocation.vertices.length)
                        + " index=" + std::to_string(allocation.indices.name) + "/" + std::to_string(indexBase)
                        + "/" + std::to_string(allocation.indices.length) + " committed=" + std::to_string(stats.committed)
                        + " live=" + std::to_string(stats.live) + " retired=" + std::to_string(stats.retired)
                        + " allocations=" + std::to_string(stats.allocations) + " reuses=" + std::to_string(stats.reuses);
                    require(!variant || vertexBase > 0, (allocationContext + " Pooled vertex test missed nonzero offset").c_str());
                    require(!variant || family < 1 || family > 2 || indexBase > 0,
                            (allocationContext + " Pooled index test missed nonzero offset").c_str());
                    require(!variant || !instances || instanceBase > 0,
                            (allocationContext + " Pooled instance test missed nonzero offset").c_str());
                    const auto vertices = read(allocation.vertices), indices = read(allocation.indices);
                    if (!variant) { referenceVertices[family] = vertices; referenceIndices[family] = indices; }
                    else require(vertices == referenceVertices[family] && indices == referenceIndices[family],
                                 (allocationContext + " Packed byte parity differs").c_str());
                    const float clip[] = {0, 0, 1, 1}, stripe[] = {0, 0, 0, 0}, steep[] = {0, 0, 0};
                    for (int direct = 0; direct < (family < 3 ? 2 : 1); ++direct) {
                        renderer.begin(extent, extent); checkDraw = true;
                        checkPhase("begin");
                        if (family < 3) renderer.draw(id, 0, extent, extent, clip, 0, 0xff276fc0, stripe, direct != 0);
                        else if (family < 5) renderer.drawBuildings(id, 0, extent, extent, 0.1f, {0xff808080, 0xffb0b0b0});
                        else if (family == 5) renderer.drawDetailed(id, 0, extent, extent, clip, 0, 0xffe7e1dc, stripe, steep);
                        else renderer.drawTrees(id, instances, 0, extent, extent, 0.1f, false, family == 7);
                        checkDraw = false;
                        renderer.endBuildings();
                        checkPhase("draw");
                        std::vector<std::uint8_t> pixels(extent * extent * 4);
                        glReadPixels(0, 0, extent, extent, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                        checkPhase("readback");
                        std::size_t visible = 0;
                        for (std::size_t pixel = 0; pixel < pixels.size(); pixel += 4)
                            if (pixels[pixel] != 249 || pixels[pixel + 1] != 245 || pixels[pixel + 2] != 237) ++visible;
                        require(visible > 0, (allocationContext + " direct=" + std::to_string(direct)
                                + " visiblePixels=0: parity draw produced only background").c_str());
                        auto& expected = reference[family * 2 + direct];
                        if (variant == 0) expected = pixels;
                        else if (expected != pixels) {
                            const auto byte = std::mismatch(expected.begin(), expected.end(), pixels.begin()).first
                                - expected.begin();
                            throw std::runtime_error(drawContext + " direct=" + std::to_string(direct) + " pixel=" + std::to_string(byte / 4)
                                + " channel=" + std::to_string(byte % 4) + " expected=" + std::to_string(expected[byte])
                                + " actual=" + std::to_string(pixels[byte]));
                        }
                        ++drawCases;
                    }
                    if (instances) renderer.remove(instances);
                    renderer.remove(id);
                    renderer.remove(padding); renderer.finishGeometryFrame();
                    if (method == 2) {
                        const auto& counters = renderer.geometryStats();
                        require(counters.maps == counters.allocations && counters.updates == 0 && counters.unmaps == 0
                                && counters.submitted > 0 && counters.copiedBytes > 0,
                                "Persistent copy used per-item map/update or omitted publication accounting");
                    }
                    renderer.release(true);
                }
            }
        }
        std::cout << "PASS pool probe=2 stateRestore=1 variants=4 drawCases=" << drawCases
                  << " rangeCases=" << rangeCases << " reuseCases=" << reuseCases
                  << " writerCases=" << writerCases
                  << " capacityCases=" << capacityCases
                  << " offsets=vertex,index,instance bytes=equal timeout=retained waitError=quarantined budget=bounded contextRestore=equal\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
