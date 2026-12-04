#pragma once
// dvas.hpp — Apple DVas v20 library model decoder (Claude 2026-12-04, iOS 3D trees). See dvas.cpp for the contract.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace iosmaps {
struct DvasPart {
    std::vector<float> positions;            // x,y,z per vertex, model units after the LOD node transforms (z up, ~0..1)
    std::vector<float> normals;              // x,y,z per vertex - OURS (area-weighted from the triangles), not Apple's
    std::vector<std::uint16_t> indices;      // triangle list
    std::vector<float> uvs;                  // u,v per vertex (Apple's, dequantized; may exceed 0..1), empty if none
    std::uint32_t mesh = 0, group = 0;       // mesh index in the file, LOD group index
    std::vector<std::pair<std::uint8_t, std::uint16_t>> materials;  // this part's group bindings: (material-map index,
                                             // material index); draw the part for a map only if it is bound here
};
struct DvasLod { std::uint8_t id = 0; std::uint16_t threshold = 0; std::vector<DvasPart> parts; };
struct DvasModel {
    float bboxMin[3]{}, bboxSize[3]{};
    std::vector<std::uint64_t> materialIds;  // DvMt ids (tag 0x1102)
    std::vector<std::uint64_t> mapIds;       // material-map ids (tag 0x1104); a tile renderable's key2 selects one
    std::vector<DvasLod> lods;               // file order: lod 0 = most detailed
};
// Whole gunzipped DVas file. Throws DecodeError on malformed input or unsupported features (embedded materials).
DvasModel decode_dvas(const std::uint8_t* data, std::size_t size);
}  // namespace iosmaps
