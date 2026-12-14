#pragma once
// Purpose: shared immutable words and appearances from LABEL_TEXT_SPEC.md; no translated bridge state.
// Invocation: initTextBridge binds Java startup; initializeTextWorker loads on core-load; tile workers prepare, VkLabels draws.
// Contract: live runs retain shape metadata only; frame-owned glyphs retain RG8 coverage/SDF or RGBA colour.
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
// Halo radius stays separate from the20-byte platform row ABI; it comes from the same parsed Apple sheet.
// uppercase: VectorKit LabelTextStyleGroup::update reads PID111 (bool) per zoom into +0x6d; set on Roads-*, SubMunicipal,
// regions and landmarks, clear on POI/water/ferry styles, matching iOS's capitalised street and neighbourhood names.
struct TextLooks : std::array<TextLook,24> { std::array<float,24> haloWidth{}; std::array<bool,24> uppercase{};
    // wrapGlyphs: point-caption line limit per zoom (PID112; 1 = VectorKit default 18, 0 = no wrap), see SourceLineBreaks.wrap.
    std::array<std::uint8_t,24> wrapGlyphs{}; };
struct PositionedGlyph { std::uint32_t font=0,id=0;float x=0,y=0; };
struct Word {
    std::string key;
    int width=0,height=0,channels=2;
    float advance=0,left=0,top=0;
    std::vector<float> cuts;
    std::vector<std::uint8_t> pixels;
    std::vector<PositionedGlyph> glyphs;
    float lineHeight=0,baseline=0,stretch=1;
    unsigned lines=1; // source-authored paragraphs; glyph y already includes the shared line leading
};
// Purpose: worker-to-render publication. Contract: image writes precede release state1; state2 is an explicit
// failed raster, never a partial image. Tile runs do not own these cells. Verification: Actions cache/bitmap tests.
struct GlyphCell { std::atomic<int> state{0};Word image; };
std::string glyphKey(const Word&,const PositionedGlyph&,int bucket);
std::shared_ptr<GlyphCell> requestGlyph(const Word&,PositionedGlyph,int bucket);
std::size_t glyphRasterCount();
int glyphPadding();
void configureGlyphRaster(int padding); // worker boot, before first source publication
// Metadata variants include the optical point bucket; glyph pixels remain keyed by actual font/glyph/raster size.
struct TextVariant { int font;float stretch;std::shared_ptr<const Word> word;int trackingBucket=12; };
struct PreparedLabel {
    std::shared_ptr<const TextLooks> looks;
    std::vector<TextVariant> variants;
    std::shared_ptr<const Word> artwork;
    float minZoom=0,endZoom=252;
    std::array<float,2> captionOffset{};
    int resolvedStyle=-1;
};
struct LabelData {
    std::vector<PreparedLabel> labels;
    std::uint32_t preparedZooms=0; // source rows already shaped; visited rows retain their immutable variants
    std::string tileId;
    std::size_t distinctWords=0,shaped=0,nativeBytes=0;
    mutable std::atomic<bool> reported{false}; // first successful presentation cost receipt only
};
void initTextBridge(JNIEnv*,jobject); // short class/method binding only, on Java startup caller
void initializeTextWorker(); // assets/fonts on core-load before manifest publication or tile workers
std::size_t trimTextCaches(); // onTrimMemory: drop decoded artwork + memoised looks (rebuilt on demand)
// Purpose: prepare optional lettering independently of drawable geometry/cache publication.
// Invocation: core's label-role worker after the source reaches the GPU. Contract: immutable input,
// immutable returned payload; render-thread result admission owns MeshStyle.text. No source mutation.
// Only the demanded camera row and its reachable optical neighbours are shaped. Previous visited rows
// share their Word objects; the worker receives that immutable snapshot instead of reading MeshStyle.text.
// Verification: CI actual upload-before-text ordering, existing text contracts and UI tour.
std::shared_ptr<const LabelData> prepareLabels(const MeshStyle&,const std::array<std::uint8_t,20>&,const std::string& tileId,
                                             int zoom,std::shared_ptr<const LabelData> previous);
}
