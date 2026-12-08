// Purpose: host acceptance for Build 1 method 3 (shared-EGL-context worker uploads).
// Invocation: g++ -std=c++17 verify_shared_upload.cpp -lEGL -lGLESv2 -lz && ./a.out
// Checks: (1) the isolated probe passes as method 3 itself (no silent fallback), and
// methods 1/2 still pass; (2) real renderer items adopt backend 3 with exact readback;
// (3) removing an item while its worker task is in flight leaks nothing in the ledger;
// (4) stop with queued work joins and later submissions fall back to current storage.
#include "host_egl_context.hpp"
#include "geometry_probe.hpp"
#include <cstdio>
#include <numeric>

int main() {
    using iosmaps::test::require;
    try {
        iosmaps::test::Context context(4, 4);
        for (unsigned m : {1u, 2u, 3u}) {
            const auto r = iosmaps::probeGeometry(m);
            std::printf("probe method=%u -> %s\n", m, r.c_str());
            require(r == "ok", "probe failed");
        }
        std::printf("probe method=4 -> %s (expected non-ok on host)\n", iosmaps::probeGeometry(4).c_str());
        iosmaps::TileGpuRenderer renderer;
        renderer.setGeometryMethod(3);
        std::vector<std::uint8_t> bytes(12 * 3000);
        std::iota(bytes.begin(), bytes.end(), 0);
        std::vector<std::uint64_t> ids;
        for (int i = 0; i < 8; ++i) { ids.push_back(renderer.add(bytes, {}, false, false)); }
        for (auto id : ids) renderer.waitGeometry(id);
        for (auto id : ids) {
            const auto a = renderer.allocation(id);
            require(a.vertices.backend == 3 && a.vertices.offset == 0 && a.vertices.length == bytes.size(), "not adopted as method 3");
            glBindBuffer(GL_COPY_READ_BUFFER, a.vertices.name);
            const void* p = glMapBufferRange(GL_COPY_READ_BUFFER, 0, a.vertices.length, GL_MAP_READ_BIT);
            require(p && std::memcmp(p, bytes.data(), bytes.size()) == 0, "method 3 bytes differ");
            glUnmapBuffer(GL_COPY_READ_BUFFER);
        }
        const auto live = renderer.geometryStats().live;
        require(live == bytes.size() * 8, "ledger live bytes differ after adoption");
        // In-flight abandon: submit then remove before any poll can adopt.
        std::size_t abandoned = 0;
        const auto submittedBefore = renderer.geometryStats().sharedSubmitted;
        for (int i = 0; i < 16; ++i) {
            auto id = renderer.add(bytes, {}, false, false);
            if (!renderer.tryUpload(id)) ++abandoned;   // still in flight: remove abandons it
            renderer.remove(id);
        }
        require(renderer.geometryStats().sharedSubmitted == submittedBefore + 16, "abandon test did not submit");
        require(abandoned > 0, "no task was in flight at removal");
        for (int i = 0; i < 50 && renderer.finishGeometryFrame(); ++i) glFinish();
        require(renderer.geometryStats().live == live, "abandoned shared tasks left live bytes");
        for (auto id : ids) renderer.remove(id);
        for (int i = 0; i < 50 && renderer.finishGeometryFrame(); ++i) glFinish();
        require(renderer.geometryStats().live == 0 && renderer.geometryStats().committed == 0, "retired method-3 names not reclaimed");
        // Stop then submit: worker refuses, buffer must fall back to current dedicated storage.
        renderer.stopGeometryWriters();
        auto late = renderer.add(bytes, {}, false, false);
        renderer.waitGeometry(late);
        const auto a = renderer.allocation(late);
        std::printf("after stop backend=%u\n", a.vertices.backend);
        require(a.vertices.backend == 0, "stopped worker did not fall back to current storage");
        std::printf("PASS shared submitted=%llu adopted=%llu failed=%llu abandoned=%zu\n",
            (unsigned long long) renderer.geometryStats().sharedSubmitted, (unsigned long long) renderer.geometryStats().sharedAdopted,
            (unsigned long long) renderer.geometryStats().sharedFailures, abandoned);
        renderer.release(true);
        return 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
