#pragma once
// apple_tiles — Apple's map tile service for iOS Maps Core: read the geod manifest, build a signed tile request.
// Written fresh 2026-12-10 from the facts in projects/iosmaps-core/JOURNAL.md "FACTS SPEC" (Apple protocol as verified in
// the old project, re-read against the live manifest on 2026-12-10). No transport here: core.cpp sends the requests.
// Slice 1 needs only the base vector tileset (style 1); other tilesets are added by the slice that draws them.
// Verification: the CI host check (.github/scripts/core_host_check.py) builds the same request in Python from the facts
// and compares it with tileRequest's output, then fetches real tiles with it.
#include "net.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace iosmaps::core::apple {
struct ServiceError : std::runtime_error { using std::runtime_error::runtime_error; };

// One manifest tileset, ready to request from.
struct Tileset {
    int style = 0;
    std::string endpoint;      // tileset URL without query or fragment (what iOS requests)
    std::string query;         // the URL's query, sent inside the Maps-Tile-Style header instead (live: "flags=40")
    std::string version;       // decimal version id
    std::string auth;          // Maps-Auth-Token value for this tileset
    std::uint32_t zooms = 0;   // bit z set = the tileset covers zoom z
    bool covers(int z) const { return z >= 0 && z < 32 && ((zooms >> z) & 1u) != 0; }
    // Coverage entries of the first version record (manifest region: 5 = min zoom, 6 = max zoom, 1..4 = tile bounds at the
    // min zoom). Order of 1..4 ASSUMED minX, minY, maxX, maxY: the live manifest only has whole-world squares (1:0, 2:0,
    // 3:2^z-1, 4:2^z-1, checked 2026-12-10), so the data cannot tell x from y. JOURNAL "SLICE 3 FACTS".
    struct Coverage { int minZ, maxZ; std::uint32_t minX, minY, maxX, maxY; };
    std::vector<Coverage> coverage;
};

// The tile the tileset really serves for a wanted tile: iOS md::TiledGEOResourceFetcher::resourceTileForTile (VectorKit
// 24B156, 0x1b65b97a4): clamp to the deepest covered level, then walk up one parent at a time until a coverage entry holds
// that level and that tile. Style 1 (levels 1-8, 10, 12, 14) answers z13 with its z12 parent. false = nothing covers it.
bool resourceTile(const Tileset& set, int z, std::uint32_t x, std::uint32_t y, int& rz, std::uint32_t& rx, std::uint32_t& ry);

struct Manifest {
    Tileset base;               // style 1, request style 1, scale 0, size 2 (first such record)
    Tileset roads;              // style 20, scale 0, size 2 (first such record); replaces the base tile's road lines
    // Optional style 58, same scale/size selection: absent coverage leaves the base independently usable.
    Tileset detail;
    Tileset buildings; // optional style73 BUILDINGS_V2; retain its own coverage/version/auth
    Tileset pois; // optional Apple style13 point features, independently versioned/covered like other sources
    std::size_t tokenBytes = 0;
    // Standard-map stylesheet (resource type 0, "default-<n>.styl", scale 1): <resource base>stylesheet/<name>, unsigned GET,
    // body must match the manifest SHA-1. Verified live 2026-12-10 (JOURNAL "SLICE 2 FACTS").
    std::string resourceBase, stylesheetName, stylesheetUrl;
    std::array<std::uint8_t, 20> stylesheetSha1{};
};

// Throws ServiceError when the manifest is malformed or has no usable base tileset.
Manifest readManifest(const std::uint8_t* data, std::size_t size);

struct Request { std::string url; net::Headers headers; };
Request tileRequest(const Tileset& set, int z, int x, int y);
}  // namespace iosmaps::core::apple
