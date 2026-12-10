// scene_bench — CI host-check timing helper for iOS Maps Core (not part of the app; built only by core-app.yml).
// Purpose: compare the cost of parsing Apple's stylesheet and of buildStyledScene between two builds of style.cpp/scene.cpp
// on the SAME runner CPU (the emulator's own timings vary several-fold between runs, so they cannot show a regression).
// Invocation: scene_bench <sheet.styl> <style-1 tile> <style-20 tile> <zoom> <iterations>
// Output: one line "bench parse_ms_median=.. scene_ms_median=.. scene_ms_min=.. batches=.. vertices=.." (median of runs).
// Status: added 2026-12-10 after run 48610272862 logged scene 248.5 ms vs 7.4 ms on a71475c; result read by Claude.
#include "scene.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> readFile(const char* path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error(std::string("cannot open ") + path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
double median(std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
}  // namespace

int main(int argc, char** argv) {
    using namespace iosmaps::core;
    using Clock = std::chrono::steady_clock;
    try {
        if (argc != 6) { std::fprintf(stderr, "usage: scene_bench sheet base roads zoom iterations\n"); return 2; }
        const auto sheetBytes = readFile(argv[1]), baseBytes = readFile(argv[2]), roadBytes = readFile(argv[3]);
        const unsigned zoom = static_cast<unsigned>(std::stoul(argv[4]));
        const int runs = std::max(1, std::stoi(argv[5]));
        std::vector<double> parse, scene;
        std::unique_ptr<style::Sheet> sheet;
        for (int i = 0; i < runs; ++i) {
            const auto t0 = Clock::now();
            sheet = style::Sheet::parse(sheetBytes.data(), sheetBytes.size());
            parse.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        }
        const auto base = decodeVectorTile(baseBytes.data(), baseBytes.size(), zoom);
        const auto roads = decodeVectorTile(roadBytes.data(), roadBytes.size(), zoom);
        SceneGeometry last;
        for (int i = 0; i < runs; ++i) {
            SceneStats stats;
            const auto t0 = Clock::now();
            last = buildStyledScene(base, roads, *sheet, static_cast<int>(zoom), stats);
            scene.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        }
        std::printf("bench parse_ms_median=%.2f scene_ms_median=%.3f scene_ms_min=%.3f batches=%zu vertices=%zu\n",
                    median(parse), median(scene), *std::min_element(scene.begin(), scene.end()), last.batches.size(),
                    last.vertices.size() / 4);
        return 0;
    } catch (const std::exception& e) { std::fprintf(stderr, "scene_bench: %s\n", e.what()); return 1; }
}
