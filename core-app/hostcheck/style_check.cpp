// Purpose: exercise the app's actual stylesheet and scene owners against a fresh contract fixture (not copied code).
// Invocation: core-app.yml compiles/runs ONLY on GitHub; argv[1] is core_style_fixture.py's valid STYL.
// Contract: check matching, zoom, inheritance, conditionals, colour byte order, width and stencil batch boundaries.
// Verification: this executable must pass before the Android build; local compilation is forbidden by the user.
#include "scene.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace iosmaps::core;
namespace {
void require(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
std::uint32_t fill(const style::Sheet& sheet, int index, const style::Attrs& attrs, int zoom) {
    std::uint32_t colour = 0;
    require(sheet.resolve(index, attrs, zoom).colour(style::kFillColour, colour), "missing fill");
    return colour;
}
}
int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: style_check fixture.styl");
        std::ifstream in(argv[1], std::ios::binary);
        require(bool(in), "fixture missing");
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        const auto sheet = style::Sheet::parse(bytes.data(), bytes.size());
        require(sheet->styleCount() == 5 && sheet->nodeCount() == 5, "table counts");
        const style::Attrs attrs{{1, 1}, {65536, 0}};
        require(sheet->match(attrs) == 3, "equal score must prefer value branch");
        require(sheet->match({{1, 2}, {65536, 0}}) == 4, "failed end chain must take undefined branch");
        require(sheet->match({{65536, 0}}) == 4, "absent attr must take undefined branch");
        require(sheet->match({{65536, 1}}) == -1, "end chain must reject missing value");
        require(fill(*sheet, 0, {}, 14) == 0xff00ff00, "inclusive zoom minimum");
        require(fill(*sheet, 0, {}, 15) == 0xff332211, "exclusive zoom maximum / ABGR");
        require(fill(*sheet, 0, attrs, 15) == 0xff0000ff, "base conditional override");
        require(fill(*sheet, 3, attrs, 15) == 0xff00ff00, "diamond conditional last occurrence / order");
        require(fill(*sheet, 4, attrs, 15) == 0x80ff0000, "own conditional after inherited list");
        float width = 0;
        require(sheet->resolve(4, attrs, 15).number(style::kWidth, width) && width == 4, "LE float width");
        VectorTile base, roads;
        base.polygons.xy = {0, 0, 1, 0, 0, 1, 0, 0, 0, 1, 1, 0}; // independent, opposite winding
        base.polygons.shapes = {{0, 3}, {3, 3}};
        base.polygons.shapeAttrs = {1, 2};
        base.polygons.attrs = {{}, {{1, 2}, {65536, 1}}, {{1, 2}, {65536, 1}}};
        roads.lines.xy = {0, 0, 0.5f, 0.5f, 1, 0, 0, 1, 0.5f, 0.5f, 1, 1};
        roads.lines.shapes = {{0, 3}, {3, 3}};
        roads.lines.shapeAttrs = {1, 2};
        roads.lines.attrs = base.polygons.attrs;
        SceneStats stats;
        const auto scene = buildStyledScene(base, roads, *sheet, 15, stats);
        require(stats.polygonUnmatched == 0 && stats.roadUnmatched == 0, "client attrs override tile state");
        require(scene.batches.size() == 9, "two area pairs, one opaque casing, two translucent stroke pairs");
        for (std::size_t i : {0u, 2u}) {
            require(scene.batches[i].kind == DrawBatch::Kind::Stencil && scene.batches[i].count == 3, "separate area stencil");
            require(scene.batches[i + 1].kind == DrawBatch::Kind::Cover, "area cover");
        }
        require(scene.batches[4].kind == DrawBatch::Kind::Line && scene.batches[4].halfWidthPt == 2,
                "zero extra casing still has base width; opaque adjacent casing batches merge");
        for (std::size_t i : {5u, 7u}) {
            const auto& mask = scene.batches[i]; const auto& cover = scene.batches[i + 1];
            require(mask.kind == DrawBatch::Kind::LineMask && cover.kind == DrawBatch::Kind::LineCover, "stroke mask/cover");
            require(mask.first == cover.first && mask.count == cover.count && mask.halfWidthPt == cover.halfWidthPt,
                    "identical stroke coverage");
        }
        std::cout << "style/scene contract checks passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
