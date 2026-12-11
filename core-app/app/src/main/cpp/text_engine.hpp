#pragma once
// Purpose: shared immutable words and appearances from LABEL_TEXT_SPEC.md; no translated bridge state.
// Invocation: initTextBridge binds Java startup; initializeTextWorker loads on core-load; tile workers prepare, VkLabels draws.
// Contract: one shape/raster per process key, RG8 text bytes retained once; colour artwork explicitly RGBA8.
// 24-row looks belong to the process cache; each label holds a shared reference and only distinct font words.
// Verification: Actions JNI/appearance/mask assertions, tile/session cost counters and real content tour.
#include "mesh.hpp"
#include <jni.h>
#include <array>
#include <atomic>
#include <memory>
#include <vector>
namespace iosmaps::core {
struct TextLook { int font=-1; float stretch=1,height=0; std::uint32_t fill=0,halo=0; };
static_assert(sizeof(TextLook)==20,"shared appearance row ABI");
using TextLooks=std::array<TextLook,24>;
struct Word {
    std::string key;
    int width=0,height=0,channels=2;
    float advance=0,left=0,top=0;
    std::vector<float> cuts;
    std::vector<std::uint8_t> pixels;
};
struct TextVariant { int font;float stretch;std::shared_ptr<const Word> word; };
struct PreparedLabel {
    std::shared_ptr<const TextLooks> looks;
    std::vector<TextVariant> variants;
    std::shared_ptr<const Word> artwork;
    float minZoom=0,endZoom=252;
    std::array<float,2> captionOffset{};
};
struct LabelData {
    std::vector<PreparedLabel> labels;
    std::string tileId;
    std::size_t distinctWords=0,shaped=0,nativeBytes=0;
    mutable std::atomic<bool> reported{false}; // first successful presentation cost receipt only
};
void initTextBridge(JNIEnv*,jobject); // short class/method binding only, on Java startup caller
void initializeTextWorker(); // assets/fonts on core-load before manifest publication or tile workers
void prepareLabels(MeshStyle&,const std::array<std::uint8_t,20>&,const std::string& tileId);
}
