#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace iosmaps {

// Purpose: report a malformed chapter without publishing a partial decoded pool.
// Invocation: thrown by ChapterReader and decode_xy_pool; callers handle at tile boundary.
// Contract: owns its message; has no logging, global state or platform dependency.
// Verification: real chapter consumption and coordinate checks in verify_native.py.
class DecodeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Purpose: consume the two distinct native integer encodings and MSB-first bits.
// Invocation: one reader per decompressed VMP4 chapter; input must outlive reader.
// Contract: cursor advances on reads; errors make this reader unusable by convention.
// No allocation, shared state, network, UI calls or implicit byte alignment.
// Verification: exercised through the three original vertex chapters.
class ChapterReader {
public:
    ChapterReader(const std::uint8_t* data, std::size_t size);
    std::uint32_t bits(unsigned width);
    std::int64_t signed_bits(unsigned width);
    std::uint32_t varuint32();
    std::uint32_t bit_varuint32();
    std::size_t bit_offset() const { return bit_offset_; }
    std::size_t next_byte_offset() const { return (bit_offset_ + 7) / 8; }

private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t bit_offset_ = 0;
};

struct Vertex {
    std::int64_t quantized_x;
    std::int64_t quantized_y;
    float x;
    float y;
    bool curve;
};

struct ShapeRange {
    std::uint32_t start;
    std::uint32_t count;
};

// Purpose: retain decoded XY geometry and the exact boundary to the height stage.
// Invocation: returned by decode_xy_pool; consumed by later feature/height decoders.
// Contract: owns vectors; preserves curve markers and integer coordinates. This is
// an XY-stage result, not a complete VMP4 tile or a drawable feature collection.
// Verification: every captured coordinate/range compared to retained real-data results.
struct XYPool {
    std::vector<Vertex> vertices;
    std::vector<ShapeRange> shapes;
    unsigned coordinate_bits = 0;
    bool curves = false;
    std::size_t end_bit_offset = 0;
};

// Purpose: implement the recovered decodeVertices preamble and XY stage.
// Invocation: pass a decompressed tag20 chapter, excluding its compression byte.
// Contract: no geographic projection, height decoding or curve flattening here.
// Rejects unsupported widths, exhausted input and inconsistent shape coverage;
// output is returned only after all declared vertices and shapes are reconciled.
// Verification: GeoServices 24B156 REA ev_78d884... and ev_ac5031...; real fixtures.
XYPool decode_xy_pool(const std::uint8_t* data, std::size_t size);

// Purpose: Apple's curve LOD stage — flatten a curve vertex pool into plain polylines.
// Port (Claude 2026-12-01, REA GeoServices 24B156, evidence codex-review/engine-stage123/geoservices/evidence/
// claude-*-v2.json) of geo::codec::_createLOD 0x192f90dfc -> lineArcSplineFlatten 0x192f933b8 ->
// quadraticBezierFlatten 0x192f937c0. Callers _readLines / _readPolygonsofType pass fine = (tile zoom > 14):
// tolerance 1/4096 of the tile when fine, else 1/1024. A shape Apple flattens to zero points (trailing control
// vertex) keeps its first vertex only, because NXYP shapes need >= 1 point; one point draws nothing.
XYPool flatten_curve_pool(const XYPool& pool, bool fine);

}  // namespace iosmaps
