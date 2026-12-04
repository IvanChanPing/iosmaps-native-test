#pragma once
#include <cstdint>
#include <string>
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
// iOS 3D trees only (Claude 2026-12-04): the style-58 tag-100 tree instances of one VMP4 tile, in the NXYP/9 trailer
// layout tile_geometry appends (empty trailer when the tile has no tag 100). Used for finer child tiles.
std::vector<std::uint8_t> tile_trees(const std::vector<std::uint8_t>& tile);
// iOS raised bridge/ramp roads (Claude 2026-12-04): style-66 road tile -> 12-byte building vertices (bldg142.hpp) for
// road shapes with style attribute 14 == 2 (GEOFeatureStyleAttributes isBridge), raised by their tag-20 heights.
// halfWidth in tile units, deckMetres = deck edge height, rgb 0xRRGGBB. See tile_wire.cpp for the full contract.
std::vector<std::uint8_t> bridge_mesh(const std::vector<std::uint8_t>& tile, float halfWidth, float deckMetres,
                                      std::uint32_t rgb, std::string* diag);
}
