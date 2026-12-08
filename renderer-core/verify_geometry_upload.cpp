#include <GLES3/gl3.h>
#include <stdexcept>

namespace {
int failDataCall = -1;
void checkedBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
    if (failDataCall == 0) {
        failDataCall = -1;
        glBufferData(0, size, data, usage); // deliberate invalid target in this candidate operation
    } else {
        if (failDataCall > 0) --failDataCall;
        glBufferData(target, size, data, usage);
    }
}
}
#define glBufferData checkedBufferData
#include "tile_gpu_renderer.hpp"
#undef glBufferData
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>

// Purpose: real-byte native publication/rollback test for the common geometry owner.
// Invocation: verify_geometry_upload NORMALIZED_REAL_XY_FILE [more real pools].
// Contract: captured XY positions become compact flat vertices, without replacement
// map data. GPU readback is a correctness check, not a timing or appearance claim.
// Verification: pending/ready descriptors, both index widths, retained reuse,
// partial vertex/index rollback, explicit deletion and real context recreation.
// Per-family layout checks use captured XY positions in the production native
// entry points, not captured 3D models; they prove transport/lengths, not 3D decoding.
int main(int argc, char** argv) {
    using iosmaps::test::require;
    if (argc < 2) return 2;
    try {
        iosmaps::test::Context context;
        std::size_t cases = 0;
        std::size_t familyCases = 0;
        for (int input = 1; input < argc; ++input) {
            std::ifstream file(argv[input], std::ios::binary);
            require(static_cast<bool>(file), "Missing real XY pool");
            std::vector<std::uint8_t> xy((std::istreambuf_iterator<char>(file)), {});
            require(!xy.empty() && xy.size() % 8 == 0, "Invalid real XY pool");
            std::vector<std::uint8_t> vertices(xy.size() / 8 * 12, 0);
            for (std::size_t v = 0; v < xy.size() / 8; ++v)
                std::memcpy(vertices.data() + v * 12, xy.data() + v * 8, 8);
            {
                iosmaps::TileGpuRenderer renderer;
                // Purpose: reconcile Java's byte estimates with native final stores
                // for every family, including normal expansion and both instance strides.
                // Invocation: one pass per unchanged real normalized XY pool.
                // Contract: layout probes reuse actual positions; no replacement fixture
                // or inference about the original tile's building/tree content.
                // Verification: upload byte count, descriptor lengths and exact readback.
                auto check = [&](std::uint64_t id, const std::vector<std::uint8_t>& input, std::size_t expected,
                                 bool expanded = false) {
                    require(renderer.uploadNow(id) == expected, "Family upload estimate differs");
                    const auto a = renderer.allocation(id);
                    require(a.vertices.length == expected && a.indices.length == 0, "Family descriptor differs from Java estimate");
                    glBindBuffer(GL_COPY_READ_BUFFER, a.vertices.name);
                    const auto* mapped = static_cast<const std::uint8_t*>(glMapBufferRange(GL_COPY_READ_BUFFER, 0, expected, GL_MAP_READ_BIT));
                    require(mapped != nullptr, "Family readback mapping failed");
                    bool equal = true;
                    if (expanded) {
                        for (std::size_t v = 0; v < input.size() / 24; ++v)
                            equal &= std::memcmp(mapped + v * 36, input.data() + v * 24, 24) == 0;
                    } else equal = std::memcmp(mapped, input.data(), input.size()) == 0;
                    require(glUnmapBuffer(GL_COPY_READ_BUFFER) && equal, "Family packed bytes differ");
                    require(renderer.uploadNow(id) == 0, "Family resident reuploaded");
                    renderer.remove(id); ++familyCases;
                };
                const std::size_t count = xy.size() / 8 / 3 * 3;
                auto layout = [&](std::size_t stride) {
                    std::vector<std::uint8_t> bytes(count * stride, 0);
                    for (std::size_t v = 0; v < count; ++v)
                        std::memcpy(bytes.data() + v * stride, xy.data() + v * 8, 8);
                    return bytes;
                };
                auto legacy = layout(12), terrain = layout(32), detailed = layout(24), mesh = layout(28);
                check(renderer.addBuildings(legacy, false), legacy, legacy.size());
                check(renderer.addBuildings(terrain, true), terrain, terrain.size());
                check(renderer.addDetailed(detailed), detailed, detailed.size() / 24 * 36, true);
                check(renderer.addTreeMesh(mesh, {}), mesh, mesh.size());
                check(renderer.addTreeInstances(detailed, false), detailed, detailed.size());
                check(renderer.addTreeInstances(mesh, true), mesh, mesh.size());
                renderer.release(true);
            }
            for (bool wide : {false, true}) {
                iosmaps::TileGpuRenderer renderer;
                std::vector<std::uint8_t> indices(xy.size() / 8 * (wide ? 4 : 2));
                for (std::size_t v = 0; v < xy.size() / 8; ++v) {
                    std::uint32_t index = static_cast<std::uint32_t>(v);
                    std::memcpy(indices.data() + v * (wide ? 4 : 2), &index, wide ? 4 : 2);
                }
                auto id = renderer.add(vertices, indices, wide, false);
                bool pending = false;
                try { renderer.allocation(id); } catch (const std::logic_error&) { pending = true; }
                require(pending, "Unsubmitted item was ready");
                require(renderer.uploadNow(id) == vertices.size() + indices.size(), "Initial bytes differ");
                const auto allocation = renderer.allocation(id);
                require(allocation.id == id && allocation.vertices.backend == 0 && allocation.indices.backend == 0,
                        "Backend/ID ownership differs");
                for (const auto& pair : {std::make_pair(allocation.vertices, &vertices), std::make_pair(allocation.indices, &indices)}) {
                    require(pair.first.offset == 0 && pair.first.length == pair.second->size(), "Slice bounds differ");
                    glBindBuffer(GL_COPY_READ_BUFFER, pair.first.name);
                    const void* mapped = glMapBufferRange(GL_COPY_READ_BUFFER, 0, pair.first.length, GL_MAP_READ_BIT);
                    require(mapped != nullptr, "Readback mapping failed");
                    const bool equal = std::memcmp(mapped, pair.second->data(), pair.first.length) == 0;
                    require(glUnmapBuffer(GL_COPY_READ_BUFFER) && equal, "Readback differs");
                }
                for (int pan = 0; pan < 60; ++pan) require(renderer.uploadNow(id) == 0, "Resident resource reuploaded");
                renderer.remove(id);
                const auto rejected = renderer.add(vertices, indices, wide, false);
                failDataCall = 1; // vertex succeeds, index fails: both must be rolled back
                bool failed = false;
                try { renderer.uploadNow(rejected); } catch (const std::runtime_error&) { failed = true; }
                require(failed && failDataCall == -1, "Partial upload failure was not exercised");
                bool removed = false;
                try { renderer.allocation(rejected); } catch (const std::out_of_range&) { removed = true; }
                require(removed && glGetError() == GL_NO_ERROR, "Partial candidate survived rollback");
                const auto retry = renderer.add(vertices, indices, wide, false);
                require(renderer.uploadNow(retry) == vertices.size() + indices.size(), "Retry bytes differ");
                renderer.release(true);
                context.recreate();
                ++cases;
            }
        }
        std::cout << "PASS geometry cases=" << cases << " familyLayouts=" << familyCases
                  << " indexWidths=2 reuses=60 partialRollback=PASS contextRecreate=PASS\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
