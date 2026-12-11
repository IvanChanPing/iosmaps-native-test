#pragma once
// Purpose: source label preparation and bounded platform raster admission, independent of Surface lifetime.
// Invocation: core JNI start, local tile workers and Vulkan label renderer. Contract: no UI/render-thread shaping;
// at most32 pending rasters, immutable metrics/looks; completed pixels wake actual frame demand.
// Verification: Actions host metadata, JNI and visible-content tour. Raster errors reach existing bounded uploader.
#include "mesh.hpp"
#include <jni.h>
#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>
namespace iosmaps::core {
struct Word {
    std::string key, text;
    int font = 0, type = 0, width = 0, height = 0;
    float stretch = 1, advance = 0, left = 0, top = 0;
    std::vector<float> cuts;
    // Guarded by raster-owner mutex; renderer takes pixels through takeWordPixels only.
    bool pending = false, failed = false;
    std::vector<std::uint8_t> pixels;
};
struct TextLook { std::shared_ptr<Word> word; float height = 0; std::uint32_t fill = 0, halo = 0; bool visible = false; };
struct LabelData { std::vector<std::array<TextLook, 24>> rows; };
void initTextBridge(JNIEnv* env, jobject assets, std::function<void()> wake);
void prepareLabels(MeshStyle& mesh, const std::array<std::uint8_t, 20>& sheetDigest);
void requestWordPixels(const std::shared_ptr<Word>& word);
std::vector<std::uint8_t> takeWordPixels(const std::shared_ptr<Word>& word);
}
