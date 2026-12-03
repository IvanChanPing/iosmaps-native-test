#pragma once
#include <cstdint>
#include <vector>

namespace iosmaps {
// Purpose: decode live VMP4 road/polygon XY pools into our NXYP view interchange.
// Invocation: worker/JNI passes complete native tile response bytes.
// Contract: follows explicit feature chapter references; no inferred pool ordering.
// This stage flattens curves and carries full polygon attrs in NXYP/6 for worker-side
// color matching, exact road-name bytes in NXYP/7, then filtered place points in NXYP/8.
// Heights remain separate.
// Verification: host test with captured native tile and freshly fetched adjacent tile.
// zoom: tile key z; selects Apple's curve-flattening tolerance (z > 14 fine). 0 = coarse (host tools).
std::vector<std::uint8_t> tile_geometry(const std::vector<std::uint8_t>& tile, unsigned zoom = 0);
}
