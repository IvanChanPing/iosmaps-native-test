#pragma once
// dvmt — Apple DvMt material sheets (style-60 assets): parse once, then answer the three questions the app asks
// (new engine, Claude 2026-12-10). Built from engine-keep/KNOWLEDGE.md s5 and checked against the Java it replaces
// (TreeAssets.nativeColour / nativeGround / baseColour / firstTexture / atlas / properties / scalars / value / varint).
// APPLE: grammar from VectorKit MaterialSheet::decodeMaterial/decodeProperty; keys 8 base RGBA, 27 albedoFactorRGB,
// 26 alpha, 9 zIndex (getMaterialFromCodec 0x1b6927f18); daytime selectors 0/1 -> 0, 69/81 -> 1, most specific wins;
// values inherit through one-based parents, then the sheet; DaVinci zoom ranges half-open with the last end included.
// OURS: ASTC texture-0 atlas stacked vertically (8192 px cap), white/grey fallbacks.
// Port of the OUTPUT, not the Java's waste: the Java re-parsed the whole file per zoom (27x for ground, 2x per colour);
// here one parse feeds every query. Results equal the Java's for every input the Java accepts (test_dvmt.cpp diffs
// against the Java methods themselves, including every truncated prefix of 20 real files).
// Deliberate difference: a property size varint larger than the bytes left is an error here; the Java cast it to int
// first (sizes >= 2^31 could wrap). No real file comes close.
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace iosmaps::dvmt {
struct Error : std::runtime_error { using std::runtime_error::runtime_error; };

struct Range { int start = 0, end = 24; std::uint8_t bytes[4] = {0, 0, 0, 0}; std::int32_t i32 = 0; };
struct Property { int kind = 0, key = 0, flag = 0; std::vector<Range> ranges; };   // kinds >= 10 are not kept
struct Material {
    int parent = -1;                                        // index (u16 - 1), -1 = none; NOT validated by parse
    std::vector<std::pair<std::uint16_t, std::int32_t>> selectors;
    std::vector<Property> props;
};
struct Sheet {
    std::int32_t version = 0;
    std::vector<Property> props;
    std::vector<Material> materials;
    std::size_t end = 0;                                    // byte offset just after the materials (texture table)
};
// Throws Error for: shorter than 20 bytes, wrong magic, truncation, a property running past the end.
Sheet parse(const std::uint8_t* data, std::size_t size);

// Building / crosswalk albedo at an integer zoom: key 27 RGB with key 8's alpha, else key 8 RGBA, else white.
// Throws Error for a parent index >= material count or a parent cycle (Java nativeColour).
std::uint32_t nativeColour(const Sheet& sheet, int zoom);

// Ground material for zooms 0..26: rgb = key 27 | 0xff000000 (white if absent), alpha = key 26 (1 if absent),
// z = key 9 (0 if absent). Same selection/inheritance and errors as nativeColour (Java nativeGround).
struct Ground { std::array<std::uint32_t, 27> rgb{}; std::array<float, 27> alpha{}; std::array<std::int32_t, 27> z{}; };
Ground nativeGround(const Sheet& sheet);

// Tree colour: material[variant] key 8 (inclusive range edges), else the sheet's key 8, else `fallback`.
std::uint32_t baseColour(const Sheet& sheet, int variant, int zoom, std::uint32_t fallback);

// Texture table entry 0 if it is an ASTC 8x8x1 file (magic 13 AB A1 5C), else empty. Never throws.
std::vector<std::uint8_t> firstTexture(const std::uint8_t* data, std::size_t size);
// Same answer from an already parsed sheet of exactly these bytes (no second parse; Astra W3 note 7).
std::vector<std::uint8_t> firstTexture(const Sheet& sheet, const std::uint8_t* data, std::size_t size);

// Stacks ASTC 8x8 textures top to bottom into one .astc file. Empty input entries = no texture. Entries that are
// invalid (bad size/dimensions, under 16 bytes, or past 8192 px total) are cleared, like the Java nulls them.
// rects[4i..4i+3] = u0, v0, du, dv of texture i inset by half a texel; 0 for untextured. astc empty = no atlas.
struct Atlas { std::vector<std::uint8_t> astc; std::vector<float> rects; };
Atlas atlas(std::vector<std::vector<std::uint8_t>>& textures);
}  // namespace iosmaps::dvmt
