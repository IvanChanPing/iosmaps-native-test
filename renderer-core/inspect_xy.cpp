#include "native_tile.hpp"
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>

// Purpose: host-only real-data verifier for the reusable XY decoder.
// Invocation: inspect_xy <decompressed-tag20-file>; writes tabular data to stdout.
// Contract: reads the selected file only; exits nonzero on I/O/decode errors.
// Verification: compare output to retained vertex/range JSON for all three pools.
int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    try {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) {
            throw iosmaps::DecodeError("cannot open chapter");
        }
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
        if (input.bad()) {
            throw iosmaps::DecodeError("cannot read chapter");
        }
        const auto pool = iosmaps::decode_xy_pool(bytes.data(), bytes.size());
        std::cout << "P " << pool.shapes.size() << ' ' << pool.vertices.size() << ' '
                  << (pool.end_bit_offset + 7) / 8 << '\n';
        for (const auto& shape : pool.shapes) {
            std::cout << "S " << shape.start << ' ' << shape.count << '\n';
        }
        std::cout << std::setprecision(9);
        for (const auto& vertex : pool.vertices) {
            std::cout << "V " << vertex.quantized_x << ' ' << vertex.quantized_y << ' '
                      << vertex.curve << ' ' << vertex.x << ' ' << vertex.y << '\n';
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
