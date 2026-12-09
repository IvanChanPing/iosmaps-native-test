#include "tile_wire.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

// Purpose: exercise the exact live-response decoder on a host without Android.
// Invocation: inspect_tile native-vmp4.bin [zoom] > geometry.nxyp (zoom = tile z; selects curve LOD like the app, default 0).
// Contract: reads original bytes; stdout is NXYP, stderr/error exit reports failure.
// Verification: verify_native.py compares actual original and neighboring tiles.
int main(int argc, char** argv) {
    if (argc != 2 && argc != 3) return 2;
    try {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) throw std::runtime_error("cannot open tile");
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
        if (input.bad()) throw std::runtime_error("cannot read tile");
        const auto geometry = iosmaps::tile_geometry(bytes, argc == 3 ? static_cast<unsigned>(std::stoul(argv[2])) : 0U);
        std::cout.write(reinterpret_cast<const char*>(geometry.data()),
                        static_cast<std::streamsize>(geometry.size()));
        if (!std::cout) throw std::runtime_error("cannot write geometry");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
