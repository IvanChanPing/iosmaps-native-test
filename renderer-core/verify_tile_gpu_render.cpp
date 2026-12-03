#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>

// Purpose: exercise the integrated native draw owner using exact TilePath output.
// Invocation: verify_tile_gpu_render MESH_FILE STROKE_FLAG OUTPUT_PPM.
// Contract: captured tile contours are the input, no fabricated map fixtures. Tests
// transport, coverage and uniform-only translation, not Apple styling/UI equivalence.
// Verification: render/nonblank readback, exact integer-pan image comparison, zero
// vertex upload on the second draw, resource eviction. Readback is not a benchmark.
int main(int argc, char** argv) {
    if (argc != 4) return 2;
    using iosmaps::test::require;
    try {
        std::ifstream input(argv[1], std::ios::binary);
        require(static_cast<bool>(input), "Missing real tile mesh");
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
        require(!input.bad() && !bytes.empty(), "Empty real tile mesh");
        iosmaps::test::Context context(512, 512);
        iosmaps::TileGpuRenderer renderer;
        bool stroke = std::string(argv[2]) == "1";
        auto id = renderer.add(bytes, stroke);
        const float clip[] = {0, 0, 1, 1}, stripe[] = {0, 0, 0, 0};
        std::vector<std::uint8_t> original(512 * 512 * 4), shifted(original.size());
        renderer.begin(512, 512);
        renderer.draw(id, 0, 512, 512, clip, stroke ? 1.5f / 512 : 0, 0xff276fc0, stripe);
        require(renderer.uploadedBytes == bytes.size(), "First draw upload count mismatch");
        glReadPixels(0, 0, 512, 512, GL_RGBA, GL_UNSIGNED_BYTE, original.data());
        require(glGetError() == GL_NO_ERROR, "First framebuffer readback failed");
        renderer.begin(512, 512);
        renderer.draw(id, 16, 512, 512, clip, stroke ? 1.5f / 512 : 0, 0xff276fc0, stripe);
        require(renderer.uploadedBytes == 0, "Pan reuploaded tile geometry");
        glReadPixels(0, 0, 512, 512, GL_RGBA, GL_UNSIGNED_BYTE, shifted.data());
        require(glGetError() == GL_NO_ERROR, "Pan framebuffer readback failed");
        std::size_t changed = 0, mismatch = 0;
        for (int y = 0; y < 512; ++y) for (int x = 0; x < 496; ++x) {
            auto a = static_cast<std::size_t>((y * 512 + x) * 4), b = a + 16 * 4;
            if (original[a] != 249 || original[a + 1] != 245 || original[a + 2] != 237) changed++;
            if (std::memcmp(original.data() + a, shifted.data() + b, 4) != 0) mismatch++;
        }
        require(changed > 0, "Real tile draw produced only background");
        require(mismatch == 0, "Uniform pan changed tile pixels");
        std::ofstream output(argv[3], std::ios::binary);
        require(static_cast<bool>(output), "Cannot create rendered artifact");
        output << "P6\n512 512\n255\n";
        for (int y = 511; y >= 0; --y) for (int x = 0; x < 512; ++x) {
            output.write(reinterpret_cast<const char*>(original.data() + (y * 512 + x) * 4), 3);
        }
        require(static_cast<bool>(output), "Rendered artifact write failed");
        renderer.remove(id); renderer.release(true);
        std::cout << "PASS visible_pixels=" << changed << " pan_mismatches=" << mismatch
                  << " initial_upload=" << bytes.size() << " pan_upload=0 renderer=" << glGetString(GL_RENDERER) << '\n';
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
