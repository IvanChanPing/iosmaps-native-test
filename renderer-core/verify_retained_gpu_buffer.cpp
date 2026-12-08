#include "retained_gpu_buffer.hpp"
#include "host_egl_context.hpp"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>

// Purpose: real-driver host acceptance of tile buffer retention and context loss.
// Invocation: verify_retained_gpu_buffer XY_FLOAT32_FILE [XY_FLOAT32_FILE ...].
// Contract: inputs are unchanged normalized XY from saved real tile pools, not
// generated shapes. Uses a host EGL pbuffer; no Android build/install or UI claim.
// Readback synchronizes deliberately for correctness, so this is not a benchmark.
// Verification: checks every input byte, clean-frame zero uploads, explicit range
// updates, resource eviction, and actual unshared EGL-context recreation.
namespace {
using iosmaps::test::Context;
using iosmaps::test::require;

void readback(const iosmaps::RetainedGpuBuffer& buffer, const std::vector<std::uint8_t>& expected) {
    glBindBuffer(GL_ARRAY_BUFFER, buffer.name());
    void* data = glMapBufferRange(GL_ARRAY_BUFFER, 0, expected.size(), GL_MAP_READ_BIT);
    require(data != nullptr, "GPU readback mapping failed");
    bool equal = std::memcmp(data, expected.data(), expected.size()) == 0;
    require(glUnmapBuffer(GL_ARRAY_BUFFER), "GPU readback became invalid");
    require(glGetError() == GL_NO_ERROR && equal, "GPU content differs from real tile bytes");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    try {
        Context context;
        std::cout << "GL " << glGetString(GL_VERSION) << " renderer " << glGetString(GL_RENDERER) << '\n';
        iosmaps::RetainedGpuBuffer buffer(GL_ARRAY_BUFFER);
        std::size_t total = 0;
        for (int i = 1; i < argc; ++i) {
            std::ifstream input(argv[i], std::ios::binary);
            require(static_cast<bool>(input), "Cannot open real XY input");
            std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
            require(!input.bad() && !bytes.empty() && bytes.size() % 8 == 0, "Invalid real XY input");
            buffer.replace(bytes);
            bool notReady = false;
            try { buffer.slice(); } catch (const std::logic_error&) { notReady = true; }
            require(notReady, "Dirty allocation published before upload");
            require(buffer.upload() == bytes.size(), "Initial transfer count differs");
            auto slice = buffer.slice();
            require(slice.backend == 0 && slice.name == buffer.name() && slice.offset == 0
                    && slice.length == bytes.size() && slice.revision != 0, "Dedicated slice descriptor mismatch");
            readback(buffer, bytes);
            const GLuint name = buffer.name();
            for (int frame = 0; frame < 60; ++frame) {
                require(buffer.upload() == 0 && buffer.name() == name, "Clean frame uploaded or replaced tile");
            }
            readback(buffer, bytes);
            buffer.update(0, bytes.data(), 8);
            require(buffer.upload() == 8, "Dirty range was not restricted to one XY vertex");
            readback(buffer, bytes);
            bool rejected = false;
            try { buffer.update(bytes.size(), bytes.data(), 1); }
            catch (const std::out_of_range&) { rejected = true; }
            require(rejected && buffer.upload() == 0, "Out-of-bounds update changed resource");
            context.recreate();
            buffer.contextLost();
            require(buffer.upload() == bytes.size(), "Context recreation did not restore full content");
            readback(buffer, bytes);
            buffer.release();
            require(buffer.name() == 0, "Eviction retained GPU name");
            require(buffer.upload() == bytes.size(), "Evicted resource did not recreate");
            readback(buffer, bytes);
            total += bytes.size() / 8;
            std::cout << argv[i] << " vertices=" << bytes.size() / 8
                      << " clean_reuses=60 dirty_bytes=8 context_restore=PASS readback=PASS\n";
            // Purpose: verify neutral upload bindings preserve another mesh's VAO.
            // Invocation: one real-data index buffer upload in each fixture iteration.
            // Contract: buffer transport checks byte ownership only; these XY bytes
            // are not submitted as indices. Verification: binding query + readback.
            GLuint vao = 0;
            glGenVertexArrays(1, &vao); glBindVertexArray(vao);
            iosmaps::RetainedGpuBuffer index(GL_ELEMENT_ARRAY_BUFFER);
            index.replace(bytes); index.upload();
            GLint attached = -1; glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &attached);
            require(attached == 0, "Upload changed a draw VAO's index attachment");
            readback(index, bytes); index.release();
            glBindVertexArray(0); glDeleteVertexArrays(1, &vao);
        }
        buffer.release();
        std::cout << "PASS pools=" << argc - 1 << " vertices=" << total << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
