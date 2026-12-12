#pragma once
// style — Apple's map stylesheet (STYL) for iOS Maps Core: parses the sheet the manifest names (resource type 0, e.g.
// default-58552.styl) and answers "what does this feature look like": match a feature's attributes to a style, then resolve
// property values (inheritance, zoom ranges, conditional styles) the way VectorKit does.
// Written fresh 2026-12-10 from the facts in projects/iosmaps-core/JOURNAL.md "SLICE 2 FACTS" (VectorKit 24B156:
// gss::StyleSheet::decodeStyl, decodeStyles, StyleMatchingTreeNode::matchAttributes, MatchingGraphEndChain::matches,
// CartoStyle::applyStyle, initConditionalStyleList, BaseRenderStyle::resolveConditionalStyles).
// Verification: CI checks the sheet parses to the last bit of every chapter and that road colours per class equal the
// independently decoded table in the journal.
#include <cstddef>
#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace iosmaps::core::style {
struct StyleError : std::runtime_error { using std::runtime_error::runtime_error; };

using Attrs = std::vector<std::pair<std::uint32_t, std::uint32_t>>;   // sorted by key, unique

// Property IDs used by the map (PropertyID values, not chapter-1 indices).
constexpr std::uint32_t kFillColour = 92, kCasingColour = 93, kWidth = 94, kCasingWidth = 97, kOrder = 104;

class Sheet {
public:
    static std::unique_ptr<Sheet> parse(const std::uint8_t* data, std::size_t size);   // throws StyleError

    // Index of the matching style, or -1. `attrs` must already include the client attributes.
    int match(const Attrs& attrs) const;

    // Resolved values of style `style` for a feature with `attrs` at integer zoom `zoom` (0..23).
    struct Values {
        bool has(std::uint32_t pid) const;
        bool colour(std::uint32_t pid, std::uint32_t& argb) const;   // 4-byte A,B,G,R value -> 0xAARRGGBB
        bool number(std::uint32_t pid, float& value) const;          // 4-byte little-endian float
        std::uint32_t integer(std::uint32_t pid) const;              // little-endian bytes (order), 0 if absent
        std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> raw;   // pid -> value bytes (bit values packed LE)
    };
    Values resolve(int style, const Attrs& attrs, int zoom) const;
    // Purpose: reuse the retained native road-text eligibility contract, including absent=true predicates.
    // Invocation: tile-worker label preparation and Actions real-tile checks. Contract: first/end ranges for91/123,
    // component0/non-alternate PID120 minimum rank; upper252 means unbounded. No geometry or glyph work.
    std::array<float,2> labelBounds(int style, const Attrs& attrs) const;
    // Purpose: share LabelStyle::styleQueryForComponent's ordinary-text attribute boundary with looks.
    // Invocation: tile label preparation/road eligibility. Contract: preserve supplied component65612,
    // otherwise0; nonalternate65594=0. Verification: source primary component query and Actions real tiles.
    static Attrs textAttributes(const Attrs&);

    std::size_t styleCount() const { return styles_.size(); }
    std::size_t nodeCount() const { return nodes_.size(); }
    std::size_t chainCount() const { return chains_.size(); }
    const std::string& checkSummary() const { return summary_; }   // bits consumed per chapter, for the log

    // Parsed content (public for the implementation helpers; read-only use elsewhere).
    struct Entry { std::uint32_t pid; std::size_t bitStart; std::uint32_t bits; std::uint8_t kind; };
    struct ZoomEntry { std::uint32_t minZoom8, maxZoom8, set; };
    struct Condition { std::uint32_t attr; std::vector<std::uint32_t> values; };
    struct Conditional { std::vector<Condition> conditions; std::uint32_t set; std::vector<ZoomEntry> zooms; };
    struct Style {
        std::uint64_t score = 0;
        std::vector<std::uint32_t> inherits;
        std::uint32_t set = 0;
        std::vector<ZoomEntry> zooms;
        std::vector<Conditional> conditionals;
    };
    struct Node {
        bool terminal = false;
        std::uint32_t style = 0, endChain = 0;           // terminal
        std::uint32_t attr = 0;                          // inner
        std::int64_t undefinedChild = -1;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> children;   // value -> node
    };

private:
    std::vector<std::uint8_t> sets20_;                 // chapter 20 bytes (property values are read from here)
    std::vector<std::vector<Entry>> sets_;
    std::vector<Style> styles_;
    std::vector<std::vector<Condition>> chains_;
    std::vector<Node> nodes_;
    std::string summary_;

    std::pair<int, std::uint64_t> matchFrom(const Attrs& attrs, std::uint32_t node, int depth, std::size_t& work) const;
    void applySet(std::uint32_t set, std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>>& out, std::size_t& work) const;
    void applyStyle(std::uint32_t style, int zoom, std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>>& out,
                    int depth, std::size_t& work) const;
    void flatConditionals(std::uint32_t style, std::vector<std::pair<std::uint32_t, std::uint32_t>>& out, int depth,
                          std::size_t& work) const;
};
}  // namespace iosmaps::core::style
