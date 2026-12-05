#pragma once

#include "retained_gpu_buffer.hpp"
#include "flyover_scene.hpp"
#include "live_flyover.hpp"
#include "davinci_lighting.hpp"
#include "davinci_ssao.hpp"
#include "davinci_ribbon.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <functional>
#include <unordered_map>

namespace iosmaps {

// Purpose: draw retained linear tile paths through GLES without replaying Canvas.
// Invocation: NativeGpuRenderer JNI calls on its GLSurfaceView render thread.
// Contract: tile coordinates/styles are supplied by the existing Java owners.
// Fill uses nonzero stencil winding; strokes union rectangles/analytic round disks.
// Clip, camera, width, colour and crosswalk mapping are uniforms, never vertex edits.
// This is an Android submission adapter, not a claim of Apple's shader parity.
// Verification: same owner is exercised by host EGL real-tile rendering tests;
// Android UI/seams/frame pacing remain subject to APK/Redroid acceptance.
class TileGpuRenderer {
public:
    // Purpose: observe real 3D draws, uniforms and effect replay, through DiagLog JNI.
    // Invocation: diagnosticsBegin/End bracket Java's MODE_3D frame.
    // Contract: counters only; no shader, uniform, geometry or admission changes.
    // Verification: host baseline/output comparisons; phone sampling requires new build.
    ShadeDiagnostics diagnostics;
    void diagnosticsBegin(bool enabled) {
        diagnostics.begin(enabled);ssao_.diagnostics=&diagnostics;
        diagnosticSample_=false;diagnosticUniformSeen_.fill(false);
    }
    std::string diagnosticsEnd() {
        diagnostics.finish();if(!diagnostics.active || !diagnostics.due)return {};
        std::ostringstream o;o<<std::setprecision(7)<<"DBG/shade3d native ";
        for(int p=0;p<2;p++) {
            o<<(p?" buildingUniforms":" groundUniforms")<<"Uploaded="<<diagnosticUniformSeen_[p];
            if(!diagnosticUniformSeen_[p])continue;
            const auto& v=diagnosticUniforms_[p];
            if(v[11]==0){o<<" {lighting=0 fog=0 otherUniforms=not-uploaded}";continue;}
            o<<" {direct="<<v[0]<<','<<v[1]<<','<<v[2]<<" ambient="<<v[3]<<','<<v[4]<<','<<v[5]
             <<" az/alt="<<v[6]<<'/'<<v[7]<<" low="<<v[8]<<" groundAO_R/I="<<v[9]<<'/'<<v[10]
             <<" AOenabled="<<(v[10]>0)<<" lighting="<<v[11]<<" fog="<<(v[12]>0)<<" fog_c="<<v[13]<<'}';
        }
        o<<" shadowIntensity="<<ribbonHalf(shadowIntensity_)<<" shadowTarget="<<shadowAllocated_<<'x'<<shadowAllocated_
         <<" ssaoIntensity="<<ssao_.settings.intensity<<" ssaoRadius="<<ssao_.settings.radius
         <<" ssaoActive="<<ssaoActive_<<" depthTarget="<<ssao_.depthWidth<<'x'<<ssao_.depthHeight
         <<" downsample/kernel/blurTargets="<<ssao_.width<<'x'<<ssao_.height;
        o<<" detailedActualDrawn="<<diagnosticGroundDrawn_<<" ribbonActualDrawn="<<diagnosticRibbonDrawn_
         <<" ribbonSkippedDisabled="<<diagnosticRibbonSkipped_;
        diagnosticGroundDrawn_=diagnosticRibbonDrawn_=diagnosticRibbonSkipped_=0;
        o<<" buildingSample="<<diagnosticSample_;
        if(diagnosticSample_) {
            o<<" paletteRGBA=";for(int k=0;k<4;k++)o<<(k?",":"")<<diagnosticFactor_[k];
            o<<" alpha="<<diagnosticFactor_[3]<<" roofRGBA=";
            for(int k=0;k<4;k++)o<<(k?",":"")<<diagnosticRoof_[k];
            o<<" wallFacingLightRGBA=";for(int k=0;k<4;k++)o<<(k?",":"")<<diagnosticWall_[k];
            o<<" sampleAssumptions=base-distance0,shadow1,SSAO1,fog0;formula=factor*(direct*Lambert+groundAO*ambient*cube)";
        }
        o<<' '<<diagnostics.report();return o.str();
    }
    TileGpuRenderer() : cover_(GL_ARRAY_BUFFER) {
        GLint stencil = 0;
        glGetIntegerv(GL_STENCIL_BITS, &stencil);
        if (stencil < 8) throw std::runtime_error("Tile renderer requires an eight-bit stencil buffer");
        const char* vertex = R"(#version 300 es
layout(location=0) in vec2 aPosition;
layout(location=1) in vec2 aOffset;
layout(location=2) in float aDisk;
uniform vec4 uTransform;
uniform float uRadius;
uniform mat4 uMVP;   // map camera (Claude 2026-12-01 pitch); at pitch 0 it reproduces the flat mapping exactly
out highp vec2 vTile;
out highp vec2 vOffset;
out highp float vDisk;
void main() {
    vTile = aPosition + aOffset * uRadius;
    vOffset = aOffset; vDisk = aDisk;
    gl_Position = uMVP * vec4(vTile * uTransform.xy + uTransform.zw, 0.0, 1.0);
})";
        const char* fragment = R"(#version 300 es
precision highp float;
in vec2 vTile;
in vec2 vOffset;
in float vDisk;
uniform vec4 uClip;
uniform vec4 uColour;
uniform vec4 uStripe;
uniform int uCover;
out vec4 colour;
void main() {
    if (vTile.x < uClip.x || vTile.y < uClip.y || vTile.x >= uClip.z || vTile.y >= uClip.w) discard;
    if (vDisk > 0.5 && dot(vOffset, vOffset) > 1.0) discard;
    if (uCover != 0 && uStripe.w != 0.0 && fract(dot(vTile, uStripe.xy) + uStripe.z) >= 0.5) discard;
    colour = uColour;
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex);
        GLuint fs = 0;
        try {
            fs = shader(GL_FRAGMENT_SHADER, fragment);
            program_ = glCreateProgram();
            glAttachShader(program_, vs); glAttachShader(program_, fs); glLinkProgram(program_);
            GLint linked = 0; glGetProgramiv(program_, GL_LINK_STATUS, &linked);
            if (!linked) {
                std::array<char, 4096> log{}; glGetProgramInfoLog(program_, log.size(), nullptr, log.data());
                throw std::runtime_error(std::string("Tile program link: ") + log.data());
            }
            glDeleteShader(vs); vs = 0; glDeleteShader(fs); fs = 0;
            transform_ = location("uTransform"); radius_ = location("uRadius"); clip_ = location("uClip");
            colour_ = location("uColour"); stripe_ = location("uStripe"); coverMode_ = location("uCover");
            mvpLoc_ = location("uMVP");
            const float quad[] = {0,0, 1,0, 0,1, 1,1};
            std::vector<std::uint8_t> bytes(4 * kStride, 0);
            for (int v = 0; v < 4; ++v) std::memcpy(bytes.data() + v * kStride, quad + 2 * v, 2 * sizeof(float));
            cover_.replace(std::move(bytes)); cover_.upload();
            glGenVertexArrays(1, &vao_); check("Tile renderer initialization");
        } catch (...) {
            if (vs) glDeleteShader(vs);
            if (fs) glDeleteShader(fs);
            if (program_) glDeleteProgram(program_);
            cover_.release();
            throw;
        }
    }
    TileGpuRenderer(const TileGpuRenderer&) = delete;
    TileGpuRenderer& operator=(const TileGpuRenderer&) = delete;

    // Purpose: retain one prepared path, uploading only on its first draw.
    // Invocation: renderer sees a new TilePath identity; native copies immutable bytes.
    // Contract: unique monotonically increasing IDs; stride/count checked before insert.
    // Verification: host driver rendering/reuse; JNI conversion checked source-side.
    // Legacy 5-float (20-byte) vertices, kept for the host verifiers: converted to the compact layout, not indexed.
    std::uint64_t add(std::vector<std::uint8_t> bytes, bool stroke) {
        if (bytes.size() % (5 * sizeof(float)) != 0) throw std::invalid_argument("Invalid retained tile vertex stride/count");
        const std::size_t n = bytes.size() / (5 * sizeof(float));
        std::vector<std::uint8_t> packed(n * kStride, 0);
        for (std::size_t i = 0; i < n; ++i) {
            float v[5]; std::memcpy(v, bytes.data() + i * 5 * sizeof(float), sizeof(v));
            std::uint8_t* out = packed.data() + i * kStride;
            std::memcpy(out, v, 2 * sizeof(float));
            out[8] = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(std::max(-1.f, std::min(1.f, v[2])) * 127)));
            out[9] = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(std::max(-1.f, std::min(1.f, v[3])) * 127)));
            out[10] = v[4] > 0.5f ? 1 : 0;
        }
        return add(std::move(packed), {}, false, stroke);
    }

    // Compact layout (Claude 2026-12-01, MapLibre-style: its LineLayoutVertex is 8 bytes + a triangle index buffer):
    // 12-byte vertex = float x, float y, int8 offset x/y (normalized), uint8 disk flag, pad. Strokes come indexed
    // (4 shared corners per quad instead of 6 copies) with 16- or 32-bit indices; fills are plain triangle lists.
    std::uint64_t add(std::vector<std::uint8_t> vertices, std::vector<std::uint8_t> indices, bool wideIndices, bool stroke) {
        if (vertices.size() % kStride != 0) throw std::invalid_argument("Invalid compact tile vertex stride");
        const std::size_t indexSize = wideIndices ? 4 : 2;
        if (indices.size() % indexSize != 0) throw std::invalid_argument("Invalid tile index stride");
        const std::size_t count = indices.empty() ? vertices.size() / kStride : indices.size() / indexSize;
        if (count > static_cast<std::size_t>(std::numeric_limits<GLsizei>::max())) throw std::invalid_argument("Tile too large");
        auto item = std::make_unique<Item>(stroke);
        item->count = static_cast<GLsizei>(count);
        item->buffer.replace(std::move(vertices));
        if (!indices.empty()) {
            item->indexed = true;
            item->indexType = wideIndices ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
            item->indices.replace(std::move(indices));
        }
        const auto id = ++next_;
        items_.emplace(id, std::move(item)); return id;
    }

    // Purpose: evict only resources no longer retained by the Java tile LRU/scene.
    // Invocation: render thread after all draws for the current scene.
    // Contract: driver handles prior in-flight references; no forced glFinish/wait.
    // Verification: host eviction tests and caller lifetime review.
    // Claude 2026-12-01: transfer an item now instead of on its first draw. Before, add() only copied bytes and
    // glBufferData ran inside draw(), so pieces first drawn at a later zoom uploaded during "resident" frames.
    std::size_t uploadNow(std::uint64_t id) {
        auto it = items_.find(id);
        if (it == items_.end()) throw std::invalid_argument("Missing retained tile resource");
        std::size_t sent = it->second->buffer.upload();
        if (it->second->indexed) sent += it->second->indices.upload();
        uploadedBytes += sent; return sent;
    }
    void remove(std::uint64_t id) {
        auto it = items_.find(id);
        if (it == items_.end()) throw std::invalid_argument("Unknown tile resource");
        if (it->second->vao) glDeleteVertexArrays(1, &it->second->vao);
        dropTreeTexture(*it->second);
        dropSurfaceTexture(*it->second);
        it->second->buffer.release(); it->second->indices.release(); items_.erase(it);
    }

    // Purpose: start an on-demand frame without changing any tile vertex buffer.
    // Invocation: GLSurfaceView onDrawFrame, once per latest immutable scene.
    // Contract: clear opaque land and stencil; expose actual upload bytes for host checks.
    // Verification: shifted real-data framebuffer comparison in host acceptance.
    void begin(int width, int height) {
        if (width <= 0 || height <= 0) throw std::invalid_argument("Invalid tile viewport");
        width_ = width; height_ = height; uploadedBytes = 0; directDraws = 0; stencilDraws = 0; buildingDraws = 0;
        shadowIntensity_ = 0;
        ssaoActive_ = false;
        glViewport(0, 0, width, height); glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE); glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilMask(0xff); glClearStencil(0); glClearColor(249.f/255, 245.f/255, 237.f/255, 1);
        glDepthMask(GL_TRUE); glClearDepthf(1.f);   // depth is used only by the 3D buildings pass
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glEnable(GL_STENCIL_TEST); glUseProgram(program_); glBindVertexArray(vao_);
        buildCamera(width, height);
        glUniformMatrix4fv(mvpLoc_, 1, GL_FALSE, mvpNdc_);
        stencilOn_ = true; maskOn_ = true; coverShadow_ = -1;
        // Also surfaces any GL error left by the previous frame's draws (they no longer glGetError per draw).
        check("Begin tile frame");
    }

    // Purpose: apply frame uniforms and draw one retained path in existing layer order.
    // Invocation: water, road casing/fill, surface, lane, crosswalk, then points.
    // Contract: parameters are source-local XY-up clips and screen-space bottom-left
    // origin with Y-down pixels. Radius is tile-space; stripe is affine phase plus flag.
    // Stencil coverage unions strokes before blending, avoiding dark overlapping joins.
    // Verification: host real-data pan/reuse tests; Android pixel parity remains pending.
    // Direct mode (Claude 2026-12-01, perf): for an OPAQUE stroke or a plain triangle mesh the stencil
    // union adds nothing visible — every covered sample gets the same opaque colour either way — so the
    // geometry is drawn straight to colour with no full-screen stencil clear and no tile-sized cover quad.
    // Stripe/clip/disk discards still apply (uCover=1 enables the stripe test in the geometry pass).
    // Only difference vs stencil mode: a triangle mesh whose overlapping triangles have opposite winding
    // is filled instead of cancelled. Translucent colours and polygon fans (water) keep the stencil path.
    void draw(std::uint64_t id, float tx, float ty, float unit, const float* clip,
              float radius, std::uint32_t argb, const float* stripe, bool direct = false) {
        auto it = items_.find(id);
        if (it == items_.end()) throw std::invalid_argument("Missing retained tile resource");
        Item& item = *it->second;
        if (item.count == 0 || (argb >> 24) == 0) return;
        uploadedBytes += item.buffer.upload();
        if (item.indexed) uploadedBytes += item.indices.upload();
        glUniform4f(transform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform4fv(clip_, 1, clip); glUniform1f(radius_, radius);
        glUniform4f(colour_, ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f,
                    (argb & 255) / 255.f, (argb >> 24) / 255.f);
        // Per-draw CPU cost (Claude 2026-12-01; build-12 log: resident frames up to 21 ms with ~230 draws):
        // no glGetError per draw (begin() checks once per frame) and stencil enable / colour mask / cover mode
        // are shadowed so unchanged state is not re-sent (vendor guidance: NVIDIA GLES tips, Samsung GL guide).
        if (direct && (argb >> 24) == 255) {
            glUniform4fv(stripe_, 1, stripe); setCover(1);
            setStencil(false); setMask(true);
            geometry(item);
            directDraws++;
            return;
        }
        stencilDraws++;
        glUniform4fv(stripe_, 1, stripe); setCover(0); setStencil(true);
        // Scissored clear (Claude 2026-12-01 perf): only this draw's clip rectangle on screen (+2 px for MSAA edge
        // samples) can hold stencil from it, so clear that, not the whole framebuffer, before each stencil draw.
        // Screen mapping is the vertex shader's: x = tx + tileX*unit, y-from-bottom = height - ty + tileY*unit.
        {
            float x0 = tx + clip[0] * unit, x1 = tx + clip[2] * unit;
            float y0 = height_ - ty + clip[1] * unit, y1 = height_ - ty + clip[3] * unit;
            // Pitched camera (Claude 2026-12-01): the clip rectangle is a quad on screen; use its projected bounds,
            // or the whole screen if any corner is behind the camera. Pitch 0 keeps the exact flat rectangle above.
            if ((pitch_ != 0.f || bearing_ != 0.f) && !projectedBounds(tx, ty, unit, clip, x0, y0, x1, y1)) {
                x0 = 0; y0 = 0; x1 = static_cast<float>(width_); y1 = static_cast<float>(height_);
            }
            const int sx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))) - 2);
            const int sy = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))) - 2);
            const int ex = std::min(width_, static_cast<int>(std::ceil(std::max(x0, x1))) + 2);
            const int ey = std::min(height_, static_cast<int>(std::ceil(std::max(y0, y1))) + 2);
            glStencilMask(0xff);
            if (ex <= sx || ey <= sy) return;      // clip is entirely off screen: nothing of this draw is visible
            glEnable(GL_SCISSOR_TEST); glScissor(sx, sy, ex - sx, ey - sy);
            glClear(GL_STENCIL_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
        }
        setMask(false);
        glStencilFunc(GL_ALWAYS, 1, 0xff);
        if (item.stroke) glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        else {
            glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR_WRAP);
            glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR_WRAP);
        }
        geometry(item);
        setMask(true);
        glStencilFunc(GL_NOTEQUAL, 0, 0xff); glStencilOp(GL_ZERO, GL_ZERO, GL_ZERO);
        setCover(1); glUniform1f(radius_, 0);
        drawCover();
    }

    // 3D buildings (Claude 2026-12-01). Apple style-73 building meshes from bldg142.cpp: opaque triangles drawn after
    // every 2D layer of every tile, with depth test, so walls/roofs of neighbouring tiles occlude each other right.
    // Camera = Apple-like perspective at pitch 0 (the map stays top-down; a point h metres up is pushed away from the
    // screen centre by D/(D - h_px)). D (camera distance) comes from NativeGpuRenderer.BUILDING_FOV_DEG - our value,
    // NOT read from VectorKit. Not clipped to the tile: Apple stores each border building whole in every tile it
    // touches, so neighbours draw identical copies that the depth test (GL_LESS) collapses.
    // Purpose: reuse building shading/retention with absolute source heights.
    // Invocation: JNI upload, terrain=true for 32-byte source-Z/material vertices.
    // Contract: legacy stride/shader arithmetic unchanged when false; absolute
    // heights use tile units like detailed ground, including negative values.
    // Verification: host GLES and legacy-byte comparison; device UI separate.
    std::uint64_t addBuildings(std::vector<std::uint8_t> vertices, bool terrain = false) {
        const auto stride = terrain ? 32U : kBuildingStride;
        if (vertices.size() % stride != 0) throw std::invalid_argument("Invalid building vertex stride");
        ensureBuildingProgram();
        auto item = std::make_unique<Item>(false);
        item->building = true;
        item->absolute = terrain;
        item->count = static_cast<GLsizei>(vertices.size() / stride);
        if (terrain) {
            for (std::size_t p = 0; p < vertices.size(); p += stride) {
                std::uint64_t material; std::memcpy(&material, vertices.data() + p + 20, 8);
                auto found = std::find(item->materials.begin(), item->materials.end(), material);
                const auto index = static_cast<unsigned>(found - item->materials.begin());
                if (found == item->materials.end()) item->materials.push_back(material);
                if (item->batches.empty() || item->batches.back()[2] != index)
                    item->batches.push_back({static_cast<unsigned>(p / stride), 0, index});
                ++item->batches.back()[1];
            }
        }
        item->buffer.replace(std::move(vertices));
        const auto id = ++next_;
        items_.emplace(id, std::move(item)); return id;
    }
    // lift = screen-pixels-per-metre / camera distance in pixels (k = height * lift, clamped to 0.9).
    const std::vector<std::uint64_t>& buildingMaterials(std::uint64_t id) const { return items_.at(id)->materials; }
    void setDaVinciLighting(const DaVinciLighting& value) {
        // Purpose: composed live values can overflow after JSON parsing. Invocation:
        // 3D uniforms. Contract: disable only invalid optional lighting/AO/fog for
        // this context; ownership/array shape errors remain JNI contract failures.
        // Verification: invalid-value host continuation and valid-default GPU probes.
        lighting_=value;
        bool badLight=false;
        for(float f:{value.azimuth,value.altitude,value.lowAltitudeStart,value.lowAltitudeSpan,
                value.lowAltitudeScale,value.worldMetresPerPixel,value.exposure})badLight|=!std::isfinite(f);
        for(float f:value.direct)badLight|=!std::isfinite(f);
        for(float f:value.ambient)badLight|=!std::isfinite(f);
        if(badLight && !lightingUnavailable_){lightingUnavailable_=true;materialReport_="lighting disabled: nonfinite composed setting";}
        if((!std::isfinite(value.aoRadius) || !std::isfinite(value.aoIntensity)) && !aoUnavailable_){
            aoUnavailable_=true;materialReport_="ground AO disabled: nonfinite composed setting";
        }
        bool badFog=!std::isfinite(value.fogRangeK) || value.fogRangeK<=1 || value.fogRangeK>=600;
        for(float f:value.skyTop)badFog|=!std::isfinite(f);
        for(float f:value.skyBottom)badFog|=!std::isfinite(f);
        if(badFog && !fogUnavailable_){fogUnavailable_=true;materialReport_="fog disabled: invalid composed setting";}
        if(lightingUnavailable_)lighting_.enabled=false;
        if(aoUnavailable_)lighting_.aoEnabled=false;
        if(fogUnavailable_)lighting_.fogEnabled=false;
    }
    // Purpose: collect the same visible 3D geometry for linear CAMERA depth.
    // Invocation: before shadows/receivers. Contract: shared typed submissions retain
    // clipping/expansion/height; pass2 selects -viewZ/far, never light projection.
    // Disabled intensity performs no allocation or collection. Optional target
    // refusal is returned once for DiagLog; main framebuffer is always restored.
    // Verification: production GLES host pass, no Android/UI parity assertion.
    bool beginSsao(const DaVinciSsaoSettings& settings,const std::array<float,3>& tint) {
        ssao_.settings=settings;ssaoTint_=tint;ssaoActive_=false;
        if (ssao_.unavailable.empty() && !settings.valid())
            ssao_.unavailable=ssaoReport_="Invalid SSAO setting; context effect disabled";
        if(!ssao_.unavailable.empty() || !lighting_.enabled || settings.intensity<=settings.minIntensity)return false;
        shadowCalls_.clear();shadowPoints_.clear();collectingDepth_=true;collectingShadows_=true;return true;
    }
    std::string finishSsao() {
        collectingShadows_=false;
        if(shadowCalls_.empty()){std::string report;report.swap(ssaoReport_);return report;}
        EffectState saved(*this);
        std::string report;
        try {
            glDisable(GL_BLEND);glDisable(GL_SCISSOR_TEST);setStencil(false);setMask(true);
            ShadeDiagnostics::Scope timing(&diagnostics,ShadeDiagnostics::Depth);
            ssao_.beginDepth(width_,height_);castingDepth_=true;
            replaySubmissions();
            endBuildings();castingDepth_=false;
            diagnostics.ran();diagnostics.probe();
            ssao_.finish(nearPlane_*ssao_.settings.metresPerPixel,farPlane_*ssao_.settings.metresPerPixel);
            check("DaVinci SSAO passes");ssaoActive_=true;
        } catch(const std::exception& error) {
            // Cleanup cannot throw before the saved main target is restored.
            castingDepth_=false;buildingsOn_=treesOn_=false;glDisable(GL_DEPTH_TEST);
            while(diagnostics.getError()!=GL_NO_ERROR){}
            ssao_.release(true);
            ssao_.unavailable=report=error.what();ssaoActive_=false;
        }
        shadowCalls_.clear();shadowPoints_.clear();
        return report;
    }
    // Purpose: collect the current visible 3D submissions, then render exactly one
    // light-view pass. Invocation: Java before receiver draws; zero intensity skips
    // collection/allocation. Contract: retained geometry, no material-alpha masking;
    // square fitted bounds, texel-snapped corners, R32F projected depth and separate
    // depth testing. GLES target support is checked, errors reach the existing UI.
    // Visual: primary-light shadows on buildings and ground. Verification: host GLES.
    bool beginShadows(float intensity, float scale, float modeScale, float exponent,
                      float fadeStart, float fadeSpan) {
        // Purpose: reject optional live configuration locally, including JNI callers.
        // Contract: one report per context; no invalid sizing conversion or map shutdown.
        // Verification: verify_effect_failures draws the real map after invalid input.
        if (shadowUnavailable_.empty() && (!std::isfinite(intensity) || !std::isfinite(scale)
                || !std::isfinite(modeScale) || !std::isfinite(exponent) || !std::isfinite(fadeStart)
                || !std::isfinite(fadeSpan) || scale<=0 || scale>1 || modeScale<=0 || modeScale>1 || fadeSpan<=0))
            shadowUnavailable_=shadowReport_="Invalid shadow setting; context effect disabled";
        if (!shadowUnavailable_.empty()) { shadowIntensity_=0;collectingShadows_=false;return false; }
        shadowIntensity_ = lighting_.enabled ? std::clamp(intensity,0.f,1.f) : 0;
        shadowCalls_.clear(); shadowPoints_.clear();
        shadowSize_ = daVinciShadowSize(width_,height_,scale,modeScale);
        shadowExponent_ = exponent; shadowFadeStart_ = fadeStart; shadowFadeSpan_ = fadeSpan;
        collectingShadows_ = shadowIntensity_ > 0;
        collectingDepth_=false;
        return collectingShadows_;
    }
    void finishShadows() {
        collectingShadows_ = false;
        // Purpose: an optional effect must never stop the map. Contract: once the float
        // shadow target is refused by this context, shadows stay off until context loss;
        // the reason is reported once to Java (DiagLog upload). Verification: host EGL.
        if (!shadowUnavailable_.empty()) { shadowIntensity_ = 0; shadowCalls_.clear(); shadowPoints_.clear(); return; }
        if (shadowCalls_.empty()) { shadowIntensity_ = 0; return; }
        const float az = lighting_.azimuth*.017453292519943295f, alt = lighting_.altitude*.017453292519943295f;
        const float ca=std::cos(az), sa=std::sin(az), ct=std::cos(alt), st=std::sin(alt);
        const float axes[3][3]={{ca,-sa,0},{sa*st,ca*st,-ct},{sa*ct,ca*ct,st}};
        float lo[3]={INFINITY,INFINITY,INFINITY}, hi[3]={-INFINITY,-INFINITY,-INFINITY};
        for (const auto& p : shadowPoints_) for(int k=0;k<3;++k) {
            float q=0; for(int j=0;j<3;++j) q+=axes[k][j]*p[j];
            lo[k]=std::min(lo[k],q); hi[k]=std::max(hi[k],q);
        }
        const float extent=std::max(hi[0]-lo[0],hi[1]-lo[1]);
        if (!(extent>0) || !(hi[2]>lo[2])) { shadowIntensity_=0; shadowCalls_.clear(); return; }
        const float step=extent/shadowSize_;
        for(int k=0;k<2;++k) {
            const float center=(hi[k]+lo[k])*.5f;
            lo[k]=std::floor((center-extent*.5f)/step)*step;
            hi[k]=std::floor((center+extent*.5f)/step)*step;
        }
        std::fill(shadowMatrix_,shadowMatrix_+16,0.f); shadowMatrix_[15]=1;
        for(int j=0;j<3;++j) {
            shadowMatrix_[4*j]=2*axes[0][j]/(hi[0]-lo[0]);
            shadowMatrix_[4*j+1]=2*axes[1][j]/(hi[1]-lo[1]);
            shadowMatrix_[4*j+2]=-axes[2][j]/(hi[2]-lo[2]);
        }
        shadowMatrix_[12]=-(hi[0]+lo[0])/(hi[0]-lo[0]);
        shadowMatrix_[13]=-(hi[1]+lo[1])/(hi[1]-lo[1]);
        shadowMatrix_[14]=hi[2]/(hi[2]-lo[2]);
        EffectState saved(*this);
        try {
        ShadeDiagnostics::Scope timing(&diagnostics,ShadeDiagnostics::Shadow);
        ensureShadowTarget();
        glBindFramebuffer(GL_FRAMEBUFFER,shadowFbo_); glViewport(0,0,shadowSize_,shadowSize_);
        setStencil(false); setMask(true); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE); glClearDepthf(1); glClearColor(1,1,1,1); glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
        castingShadow_=true;
        replaySubmissions();
        endBuildings();
        check("DaVinci shadow pass");
        diagnostics.ran();
        } catch (const std::exception& refused) {
            while (diagnostics.getError() != GL_NO_ERROR) {}
            releaseShadowTarget();
            shadowUnavailable_ = shadowReport_ = refused.what();
            shadowIntensity_ = 0;
        }
        castingShadow_=false; shadowCalls_.clear(); shadowPoints_.clear();
    }
    // Purpose: resolve native albedo per retained material run without re-uploading
    // geometry. Contract: explicit presence is separate from RGBA, including zero;
    // absent entries retain old colour. Alpha survives to the blended output.
    // Invocation: 3D JNI draw only. Verification: host material and GLES probes.
    void drawBuildings(std::uint64_t id, float tx, float ty, float unit, float lift,
                       const std::vector<std::uint32_t>& palette = {}, const std::vector<std::uint8_t>& present = {},
                       const std::vector<float>& factors = {}, const std::vector<float>& ssao = {}) {
        auto it = items_.find(id);
        if (it == items_.end() || !it->second->building) throw std::invalid_argument("Missing building resource");
        Item& item = *it->second;
        if (item.count == 0) return;
        if (collectingShadows_) {
            if(diagnostics.active){if(collectingDepth_)++diagnostics.depthSubmissions;else ++diagnostics.casters;}
            if(!collectingDepth_)shadowBounds(item,tx,ty,unit,item.absolute ? unit : lift*distance_/10.f);
            shadowCalls_.push_back({0,id,0,tx,ty,unit,lift,0,false,{}}); return;
        }
        ShadeDiagnostics::Scope timing(&diagnostics,castingDepth_?ShadeDiagnostics::Depth:castingShadow_?ShadeDiagnostics::Shadow:ShadeDiagnostics::Building);
        if(diagnostics.active && !castingDepth_ && !castingShadow_)++diagnostics.receivers;
        uploadedBytes += item.buffer.upload();
        if (!buildingsOn_) {
            setStencil(false); setMask(true);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
            glUseProgram(buildingProgram_); buildingsOn_ = true;
            glUniformMatrix4fv(buildingMVP_, 1, GL_FALSE, mvpNdc_);
            glUniform1f(buildingDist_, distance_);
        } else resumeBuildingProgram();
        glUniform4f(buildingTransform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform1f(buildingLift_, item.absolute ? unit / distance_ : lift / 10.f);
        glUniform1i(buildingAbsolute_, item.absolute ? 1 : 0);
        applyDaVinciLighting(buildingProgram_);
        applyShadow(buildingProgram_);
        glUniform4f(buildingAlbedo_, 0, 0, 0, 0);
        glUniform1i(glGetUniformLocation(buildingProgram_,"uHasAlbedo"),0);
        glUniform1f(glGetUniformLocation(buildingProgram_,"uMaterialSSAO"),1);
        if (item.absolute && (!palette.empty() || !factors.empty())) {
            geometry(item, false);
            for (const auto& batch : item.batches) {
                glUniform1f(glGetUniformLocation(buildingProgram_,"uMaterialSSAO"),batch[2]<ssao.size()?ssao[batch[2]]:1);
                const auto c = batch[2] < palette.size() ? palette[batch[2]] : 0;
                const bool has=batch[2]<palette.size() && (present.empty()?c!=0:batch[2]<present.size() && present[batch[2]]!=0);
                glUniform1i(glGetUniformLocation(buildingProgram_,"uHasAlbedo"),has?1:0);
                glUniform4f(buildingAlbedo_, ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f,
                            (c & 255) / 255.f, (c >> 24) / 255.f);
                const std::size_t offset=batch[2]*5;
                if(offset+5<=factors.size()) {
                    glUniform1i(glGetUniformLocation(buildingProgram_,"uHasAlbedo"),factors[offset]>0?1:0);
                    glUniform4fv(buildingAlbedo_,1,factors.data()+offset+1);
                    if(diagnostics.active && diagnostics.due && !diagnosticSample_ && factors[offset]>0 && !castingDepth_ && !castingShadow_)
                        diagnosticBuilding(factors.data()+offset+1);
                }
                glDrawArrays(GL_TRIANGLES, batch[0], batch[1]);
                diagnostics.count(batch[1]/3);
            }
        } else geometry(item);
        buildingDraws++;
    }
    // Purpose: retain detailed XYZ and per-face normals at float precision.
    // Invocation: JNI addDetailed, within the Java tile upload budget.
    // Contract: input six floats (XYZ, expansion XY, disk); output nine floats with
    // a face normal and optional float2 UV (eleven output floats). addRibbon supplies
    // native lane triangles and UVs; width is a uniform, Z is never
    // quantized into the building format. Degenerate triangles have a zero normal.
    // Verification: actual captured meshes through the host EGL owner.
    std::uint64_t addDetailed(std::vector<std::uint8_t> vertices, const std::vector<float>& uv = {}) {
        if (vertices.size() % 72 != 0) throw std::invalid_argument("Detailed triangle stride");
        if (!uv.empty() && uv.size() != vertices.size()/24*2) throw std::invalid_argument("Detailed UV stride");
        ensureSurfaceProgram();
        std::vector<std::uint8_t> packed(vertices.size() / 24 * 44);
        for (std::size_t t = 0; t < vertices.size() / 72; ++t) {
            float v[3][6]; std::memcpy(v, vertices.data() + t * 72, sizeof(v));
            for (const auto& p : v) for (float f : p)
                if (!std::isfinite(f)) throw std::invalid_argument("Nonfinite detailed vertex");
            float a[3], b[3];
            for (int k = 0; k < 3; ++k) {
                a[k] = v[1][k] - v[0][k]; b[k] = v[2][k] - v[0][k];
                if (k < 2) { a[k] += v[1][k + 3] - v[0][k + 3]; b[k] += v[2][k + 3] - v[0][k + 3]; }
            }
            float n[3] = {a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]};
            const float length = std::sqrt(n[0]*n[0]+n[1]*n[1]+n[2]*n[2]);
            if (length > 0) for (float& f : n) f /= length;
            for (int k = 0; k < 3; ++k) {
                auto* dst = packed.data() + (t * 3 + k) * 44;
                std::memcpy(dst, v[k], 24); std::memcpy(dst + 24, n, 12);
                if (!uv.empty()) {
                    const float halfUV[]={ribbonHalf(uv[(t*3+k)*2]),ribbonHalf(uv[(t*3+k)*2+1])};
                    std::memcpy(dst+36,halfUV,8); // native half2 storage before interpolation
                }
            }
        }
        auto item = std::make_unique<Item>(false);
        item->surface = true; item->count = static_cast<GLsizei>(packed.size() / 44);
        item->buffer.replace(std::move(packed));
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }

    // Purpose: native RibbonMesh topology with the shared ground VBO/texture lifetime.
    // Contract: one input group retains phase across every strip; source retained only
    // for live epsilon rebuilds. MAP has no caller. Verification: real24-strip host test.
    std::uint64_t addRibbon(std::vector<std::uint8_t> source) {
        auto mesh=daVinciRibbon(source);
        auto id=addDetailed(std::move(mesh.vertices),mesh.uv);
        Item& item=*items_.at(id);item.ribbon=true;item.ribbonSource=std::move(source);
        return id;
    }
    // Purpose/invocation: live native layout before every ribbon colour/depth draw.
    // Contract: width/metric/phase are uniforms; epsilon rebuilds from original XYZ,
    // never expanded geometry. Verification: real-tile GPU live-toggle/rebuild probe.
    void ribbonStyle(std::uint64_t id,float width,float unitsPerMetre,float vScale,
                     float elevation,float epsilon,bool textured) {
        Item& item=*items_.at(id);
        if(!item.ribbon)throw std::invalid_argument("Not a ribbon resource");
        if(ribbonUnavailable_)return;
        bool invalid=width<0 || unitsPerMetre<=0 || epsilon<0 || !std::isfinite(width*unitsPerMetre)
            || !std::isfinite(elevation*unitsPerMetre);
        for(float f : {width,unitsPerMetre,vScale,elevation,epsilon})
            invalid|=!std::isfinite(f);
        if(invalid){ribbonUnavailable_=true;materialReport_="ribbons disabled: invalid live style";return;}
        if(item.ribbonEpsilon!=epsilon) {
            auto mesh=daVinciRibbon(item.ribbonSource,epsilon);
            const auto replacement=addDetailed(std::move(mesh.vertices),mesh.uv);
            item.buffer.replace(items_.at(replacement)->buffer.data());
            remove(replacement);item.ribbonEpsilon=epsilon;
        }
        item.ribbonRadius=.5f*width*unitsPerMetre;
        item.ribbonVScale=ribbonVScale(width,unitsPerMetre,item.textureWidth,item.textureHeight)*vScale;
        item.ribbonElevation=elevation*unitsPerMetre;item.ribbonTextured=textured;
    }

    // Purpose: upload worker-decoded native texture once when a material changes.
    // Invocation: Java GL upload budget. Contract: shared RGBA images use repeat UVs and
    // multiply float factor RGBA. No filesystem/image decode on this thread.
    // Visual: actual diffuse image. Verification: native PNG and host GLES probes.
    std::size_t materialTextureBytes() const { return materialTextureBytes_; }
    bool hasSurfaceTexture(std::uint64_t key) const { return sharedSurfaceTextures_.count(key)!=0; }
    std::string takeMaterialReport() { std::string report;report.swap(materialReport_);return report; }
    void surfaceMaterial(std::uint64_t id,const float* factor,const std::vector<std::uint8_t>& pixels,int w,int h,float ssao=1,std::uint64_t key=0) {
        Item& item=*items_.at(id);
        item.ssao=ssao;
        item.textureWidth=w;item.textureHeight=h;
        std::copy_n(factor,4,item.factor.begin()); item.hasMaterial=true;
        // Purpose: share actual image identity across bindings/zoom rows and account
        // residency once. Invocation: prepare under the Java GPU budget. Contract:
        // key is worker-interned; host callers hash actual bytes. Uniform-only updates
        // send no pixels. Last reference releases bytes. A GL refusal disables only
        // material textures for this context and preserves factor-only map drawing.
        // Verification: shared-image/refcount and forced-refusal host probes.
        if(!key && !pixels.empty()) {
            key=1469598103934665603ull;
            for(auto b:pixels)key=(key^b)*1099511628211ull;
            key=(key^std::uint64_t(w))*1099511628211ull;key=(key^std::uint64_t(h))*1099511628211ull;
        }
        if(item.surfaceKey==key)return;
        dropSurfaceTexture(item);
        if(!key || materialTexturesUnavailable_)return;
        auto found=sharedSurfaceTextures_.find(key);
        if(found!=sharedSurfaceTextures_.end()) {
            item.surfaceKey=key;item.surfaceTex=found->second.name;++found->second.references;return;
        }
        if(w<=0 || h<=0 || pixels.size()!=std::size_t(w)*h*4)throw std::invalid_argument("Ground texture dimensions");
        EffectState saved(*this);GLuint texture=0;
        try {
            glGenTextures(1,&texture);glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,texture);
            glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
            check("Native ground texture upload");
            sharedSurfaceTextures_.emplace(key,SurfaceTexture{texture,1,pixels.size()});
            item.surfaceKey=key;item.surfaceTex=texture;materialTextureBytes_+=pixels.size();uploadedBytes+=pixels.size();
        } catch(const std::exception& error) {
            if(texture)glDeleteTextures(1,&texture);
            while(diagnostics.getError()!=GL_NO_ERROR){}
            materialTexturesUnavailable_=true;materialReport_=error.what();
            for(auto& entry:items_)dropSurfaceTexture(*entry.second);
        }
    }

    // Purpose: project source surfaces with the common camera, clipping by source tile.
    // Invocation: 3D surface pass before buildings, after flat map tiles.
    // Contract: same scene depth, no lift cap or Z bias. LEQUAL retains ordered paint
    // on equal-depth source faces. This is the port render state, not recovered iOS
    // global pass policy. Each call restores the flat program/depth state.
    // Visual: native factor/image albedo with optional face-steepness darkening;
    // actual mapped crosswalk pixels, no analytical stripes. Undersides are not culled.
    void drawDetailed(std::uint64_t id, float tx, float ty, float unit, const float* clip,
                      float radius, std::uint32_t argb, const float* stripe, const float* steep) {
        auto it = items_.find(id);
        if (it == items_.end() || !it->second->surface) throw std::invalid_argument("Missing detailed resource");
        Item& item = *it->second;
        if(item.ribbon)radius=item.ribbonRadius;
        if(item.ribbon && ribbonUnavailable_){if(diagnostics.active && !collectingShadows_ && !castingShadow_ && !castingDepth_)++diagnosticRibbonSkipped_;return;}
        if (collectingShadows_) {
            if(diagnostics.active){if(collectingDepth_)++diagnostics.depthSubmissions;else ++diagnostics.casters;}
            if(!collectingDepth_)shadowBounds(item,tx,ty,unit,unit,radius);
            const std::array<float,4> bounds{clip[0],clip[1],clip[2],clip[3]};
            shadowCalls_.push_back({1,id,0,tx,ty,unit,0,radius,false,bounds}); return;
        }
        ShadeDiagnostics::Scope timing(&diagnostics,castingDepth_?ShadeDiagnostics::Depth:castingShadow_?ShadeDiagnostics::Shadow:item.ribbon?ShadeDiagnostics::Ribbon:ShadeDiagnostics::Ground);
        if(diagnostics.active && !castingDepth_ && !castingShadow_)++diagnostics.receivers;
        uploadedBytes += item.buffer.upload();
        setStencil(false); setMask(true); glDisable(GL_SCISSOR_TEST); glDisable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_TRUE);
        glUseProgram(surfaceProgram_);
        applyDaVinciLighting(surfaceProgram_);
        applyShadow(surfaceProgram_);
        glUniform1f(glGetUniformLocation(surfaceProgram_,"uMaterialSSAO"),item.ssao);
        glUniformMatrix4fv(surfaceMVP_, 1, GL_FALSE, mvpNdc_);
        glUniform4f(surfaceTransform_, 2*unit/width_, 2*unit/height_, 2*tx/width_-1, 1-2*ty/height_);
        glUniform1f(surfaceUnit_, unit); glUniform1f(surfaceRadius_, radius);
        glUniform1i(glGetUniformLocation(surfaceProgram_,"uRibbon"),item.ribbon?1:0);
        glUniform1f(glGetUniformLocation(surfaceProgram_,"uRibbonVScale"),item.ribbonVScale);
        glUniform1f(glGetUniformLocation(surfaceProgram_,"uRibbonElevation"),item.ribbonElevation);
        glUniform4fv(surfaceClip_, 1, clip); glUniform4fv(surfaceStripe_, 1, stripe);
        glUniform3fv(surfaceSteep_, 1, steep);
        glUniform4f(surfaceColour_, ((argb>>16)&255)/255.f, ((argb>>8)&255)/255.f, (argb&255)/255.f, (argb>>24)/255.f);
        if(item.hasMaterial)glUniform4fv(surfaceColour_,1,item.factor.data());
        glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,item.surfaceTex);
        glUniform1i(glGetUniformLocation(surfaceProgram_,"uDiffuse"),0);
        glUniform1i(glGetUniformLocation(surfaceProgram_,"uDiffuseEnabled"),item.surfaceTex && (!item.ribbon || item.ribbonTextured)?1:0);
        geometry(item);
        glDisable(GL_DEPTH_TEST); glUseProgram(program_);
        check("Draw detailed surfaces");
        if(diagnostics.active && !castingShadow_ && !castingDepth_){if(item.ribbon)++diagnosticRibbonDrawn_;else ++diagnosticGroundDrawn_;}
        diagnostics.ran();
    }
    void endBuildings() {
        if (!buildingsOn_) return;
        if (treeVao_) glBindVertexArray(0);
        glDisable(GL_DEPTH_TEST); glUseProgram(program_); buildingsOn_ = false; treesOn_ = false;
        check("Draw buildings");
    }
    // iOS 3D trees (Claude 2026-12-04). Library models (dvas.cpp) drawn instanced in the building pass with the same
    // camera/height convention as drawBuildings, so trees and buildings share one depth buffer. Mesh vertex = 20 bytes:
    // f32 x, y, z (model units, z up, ~0..1), snorm8 normal x, y, z + textured flag (127 = sample the atlas), unorm8
    // r, g, b + pad, f32 u, v in the mesh's ASTC 8x8 atlas (TreeAssets.atlas: the parts' DvMt texture 0 stacked
    // vertically, UV row 0 = data row 0, checked on the host with the statue). Instance = 24 bytes:
    // f32 x, y (tile units, y up), yaw (radians), sx, sy, sz (tile units). Height on screen = z * sz * unit px, i.e. the
    // same Mercator tile scale as x/y, so a tree keeps its proportions at every zoom (pass lift = unit / camera distance).
    // Lighting is OURS (fixed light, ambient + Lambert), not read from VectorKit.
    std::uint64_t addTreeMesh(std::vector<std::uint8_t> vertices, std::vector<std::uint8_t> astc) {
        if (vertices.empty() || vertices.size() % kTreeStride != 0) throw std::invalid_argument("Invalid tree vertex stride");
        ensureTreeProgram();
        auto item = std::make_unique<Item>(false);
        item->tree = true; item->count = static_cast<GLsizei>(vertices.size() / kTreeStride);
        item->astc = std::move(astc);
        item->buffer.replace(std::move(vertices));
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }
    // Purpose: retain the source model base Z without rebuilding on live toggles.
    // Invocation: JNI uses elevated=true, legacy host callers retain 24-byte input.
    // Contract: optional seventh float is tile-local absolute Z; same LRU ownership.
    // Verification: host shader and source transform checks.
    std::uint64_t addTreeInstances(std::vector<std::uint8_t> instances, bool elevated = false) {
        const auto stride = elevated ? 28U : kTreeInstanceStride;
        if (instances.empty() || instances.size() % stride != 0) throw std::invalid_argument("Invalid tree instance stride");
        auto item = std::make_unique<Item>(false);
        item->absolute = elevated;
        item->treeInstances = true; item->count = static_cast<GLsizei>(instances.size() / stride);
        item->buffer.replace(std::move(instances));
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }
    void drawTrees(std::uint64_t mesh, std::uint64_t instances, float tx, float ty, float unit, float lift, bool textured, bool terrain = false) {
        auto m = items_.find(mesh), in = items_.find(instances);
        if (m == items_.end() || !m->second->tree || in == items_.end() || !in->second->treeInstances)
            throw std::invalid_argument("Missing tree resource");
        Item& mi = *m->second; Item& ii = *in->second;
        if (collectingShadows_) {
            if(diagnostics.active){if(collectingDepth_)++diagnostics.depthSubmissions;else ++diagnostics.casters;}
            if(!collectingDepth_) {
            const auto& data=ii.buffer.data(); const unsigned stride=ii.absolute?28:24;
            const auto box=itemBounds(mi);
            auto& corners=ii.treeShadowPoints[(mesh<<1)|(terrain?1:0)];
            if(corners.empty()) {
            for(std::size_t off=0;off<data.size();off+=stride) {
                float v[7]={}; std::memcpy(v,data.data()+off,stride);
                const float cosine=std::cos(v[2]),sine=std::sin(v[2]);
                for(int c=0;c<8;++c) {
                    float x=box[(c&1)?3:0]*v[3], y=box[(c&2)?4:1]*v[4], z=box[(c&4)?5:2]*v[5];
                    float px=v[0]+cosine*x-sine*y;
                    float py=v[1]+sine*x+cosine*y;
                    corners.push_back({px,py,z+(terrain?v[6]:0)});
                }
            }
            }
            for(const auto& p:corners)shadowPoints_.push_back({tx-width_*.5f+p[0]*unit,height_*.5f-ty+p[1]*unit,p[2]*unit});
            }
            shadowCalls_.push_back({2,mesh,instances,tx,ty,unit,lift,0,terrain,{}}); return;
        }
        uploadedBytes += mi.buffer.upload(); uploadedBytes += ii.buffer.upload();
        if (!buildingsOn_) {
            setStencil(false); setMask(true);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE); buildingsOn_ = true;
        }
        if (!treesOn_) {
            glUseProgram(treeProgram_); treesOn_ = true;
            glUniformMatrix4fv(treeMVP_, 1, GL_FALSE, mvpNdc_);
            glUniform1f(treeDist_, distance_);
        }
        glUniform4f(treeTransform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform1f(treeLift_, lift);
        glUniform1i(treeTerrain_, terrain && ii.absolute ? 1 : 0);
        applyShadow(treeProgram_);
        const bool sample = textured && treeTexture(mi);
        glUniform1f(treeUseTex_, sample ? 1.f : 0.f);
        if (sample) { glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, mi.tex); }
        if (treeVao_ == 0) glGenVertexArrays(1, &treeVao_);
        glBindVertexArray(treeVao_);
        glBindBuffer(GL_ARRAY_BUFFER, mi.buffer.name());
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, kTreeStride, nullptr);
        glVertexAttribPointer(1, 4, GL_BYTE, GL_TRUE, kTreeStride, reinterpret_cast<void*>(12));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, kTreeStride, reinterpret_cast<void*>(16));
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 2, GL_FLOAT, GL_FALSE, kTreeStride, reinterpret_cast<void*>(20));
        glVertexAttribDivisor(0, 0); glVertexAttribDivisor(1, 0); glVertexAttribDivisor(2, 0); glVertexAttribDivisor(5, 0);
        glBindBuffer(GL_ARRAY_BUFFER, ii.buffer.name());
        glEnableVertexAttribArray(3); glEnableVertexAttribArray(4);
        const auto stride = ii.absolute ? 28U : kTreeInstanceStride;
        glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, stride, nullptr);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(8));
        if (ii.absolute) {
            glEnableVertexAttribArray(6);
            glVertexAttribPointer(6, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(24));
            glVertexAttribDivisor(6, 1);
        } else { glDisableVertexAttribArray(6); glVertexAttrib1f(6, 0); }
        glVertexAttribDivisor(3, 1); glVertexAttribDivisor(4, 1);
        glDrawArraysInstanced(GL_TRIANGLES, 0, mi.count, ii.count);
        diagnostics.count(static_cast<unsigned long long>(mi.count/3)*ii.count);
        treeDraws++;
        glBindVertexArray(0);
    }
    // Purpose: restore the building program after a tree draw so following drawBuildings calls keep working.
    // Invocation: drawBuildings when the last draw in the pass was a tree.
    void resumeBuildingProgram() {
        if (!treesOn_) return;
        glUseProgram(buildingProgram_); treesOn_ = false;
        glUniformMatrix4fv(buildingMVP_, 1, GL_FALSE, mvpNdc_); glUniform1f(buildingDist_, distance_);
    }
    std::size_t treeDraws = 0;
    std::size_t buildingDraws = 0;

    // Map camera pitch (Claude 2026-12-01; user: "allow it to be tilted but do not always have tilt"). Radians, 0 = flat
    // top-down (the default, identical to the renderer before pitch existed). Takes effect at the next begin().
    // Camera = perspective(FOV) * translate(0,0,-distance) * rotateX(-pitch) about the screen-centre ground point, in
    // "flat pixel" world space: origin screen centre, x right, y up, z towards the viewer, 1 unit = 1 flat screen px.
    // distance = (height/2)/tan(FOV/2) - the same camera NativeGpuRenderer.BUILDING_FOV_DEG uses for building lift.
    static constexpr float kFovDeg = 30.f;
    void setPitch(float radians) { pitch_ = std::isfinite(radians) ? std::max(0.f, std::min(1.2f, radians)) : 0.f; }
    // Camera bearing (Claude 5zer 2026-12-02; user: "the ability to spin the camera with fingers"). Radians; the map
    // turns about the screen-centre ground point: view = translate(0,0,-D) * rotateX(-pitch) * rotateZ(bearing).
    void setBearing(float radians) { bearing_ = std::isfinite(radians) ? radians : 0.f; }
    float pitch() const { return pitch_; }
    const float* cameraPx() const { return mvp_; }   // flat-pixel world -> clip (for the Flyover layer)
    float cameraDistance() const { return distance_; }

    // Authentic iOS Flyover (Claude 2026-12-01; user: a 3D button that shows the photo buildings ON TOP OF the map,
    // tilted with it). One prebaked scene (flyover_scene.hpp) owned here so context loss releases it with the rest.
    // drawFlyover runs after every tile's 2D layers, in the same frame and with the same camera (mvp_ = flat px ->
    // clip), so the photo mesh stays glued to the iOS streets at any pan/zoom/pitch. tx/ty = scene origin in flat px
    // from screen centre (y up), ppm = screen px per ground metre, ground = scene "up" value drawn at map level.
    void loadFlyover(const std::vector<std::uint8_t>& mesh, const std::vector<std::uint8_t>& splats, std::vector<FlyoverAtlas> atlases) {
        if (flyover_) { flyover_->release(true); flyover_.reset(); }
        flyover_ = std::make_unique<FlyoverScene>(mesh, splats, std::move(atlases));
        glUseProgram(program_); glBindVertexArray(vao_);
    }
    bool hasFlyover() const { return flyover_ != nullptr; }
    void drawFlyover(float tx, float ty, float ppm, float ground) {
        if (!flyover_) return;
        setStencil(false); setMask(true);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
        flyover_->draw(mvp_, tx, ty, ppm, ground);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(program_); glBindVertexArray(vao_);
        check("Draw flyover");
    }

    // LIVE iOS Flyover (Claude 5zer 2026-12-02; "Flyover" mode button): streamed tiles owned by live_ (live_flyover.hpp),
    // drawn after the 2D tiles with the same camera; see LiveFlyover::draw for the params layout. Restores the 2D state.
    std::uint64_t addLive(std::vector<LiveFlyoverPart> parts, const std::vector<std::uint8_t>& splats, int splatVerts,
                          const std::vector<float>& groups) {
        const auto id = live_.add(std::move(parts), splats, splatVerts, groups);
        glUseProgram(program_); glBindVertexArray(vao_);
        return id;
    }
    void removeLive(std::uint64_t id) { live_.remove(id); }
    std::size_t liveBytes(std::uint64_t id) const { return live_.bytes(id); }
    int liveSorts() const { return live_.lastSorts; }
    int drawLive(const std::uint64_t* ids, const float* params, int n, float sortRel, double sortBudgetMs) {
        setStencil(false); setMask(true);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
        // Eye in flat px: rotateZ(-bearing) of (0, -D sin p, D cos p) (see buildCamera).
        const float ey = -distance_ * std::sin(pitch_), cb = std::cos(bearing_), sb = std::sin(bearing_);
        const float eye[3] = {sb * ey, cb * ey, distance_ * std::cos(pitch_)};
        const int pending = live_.draw(mvp_, eye, ids, params, n, sortRel, sortBudgetMs);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(program_); glBindVertexArray(vao_);
        check("Draw live flyover");
        return pending;
    }

    // Tile cross-fade layer (restored 2026-12-01 from docs/parked/TILE_CROSSFADE_PARKED.md; used only when
    // NativeGpuRenderer.TILE_FADE is true — default off).
    // Flash fix (2026-12-04, screen recording: cream wedges over the map for single frames while turned 19-36 deg):
    // the layer used to be cleared to opaque land and blended back over an UNROTATED screen rectangle, so the cleared
    // land around a rotated fading tile washed over its neighbours. Now the layer starts transparent, each fading
    // tile first paints its own ground through its rotated outline (groundTile), and composite() blends back only
    // pixels a tile painted (layer alpha), scissored to the tile's projected bounds.
    void beginLayer(int width, int height) {
        ensureLayer(width, height);
        glBindFramebuffer(GL_FRAMEBUFFER, layerFbo_);
        begin(width, height);
        glClearColor(0.f, 0.f, 0.f, 0.f); glClear(GL_COLOR_BUFFER_BIT);
    }
    void endLayer() { glBindFramebuffer(GL_FRAMEBUFFER, 0); }
    // Opaque ground for one tile, exactly its clip area through the map camera (the shared unit quad + uClip discard).
    void groundTile(float tx, float ty, float unit, const float* clip, std::uint32_t argb) {
        glUniform4f(transform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform4fv(clip_, 1, clip); glUniform1f(radius_, 0);
        glUniform4f(colour_, ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f,
                    (argb & 255) / 255.f, (argb >> 24) / 255.f);
        const float noStripe[] = {0, 0, 0, 0};
        glUniform4fv(stripe_, 1, noStripe); setCover(1);
        setStencil(false); setMask(true);
        drawCover();
    }
    void composite(float alpha, float tx, float ty, float unit, const float* clip) {
        if (layerTex_ == 0) return;
        float x0 = tx + clip[0] * unit, x1 = tx + clip[2] * unit;
        float y0 = height_ - ty + clip[1] * unit, y1 = height_ - ty + clip[3] * unit;
        if ((pitch_ != 0.f || bearing_ != 0.f) && !projectedBounds(tx, ty, unit, clip, x0, y0, x1, y1)) {
            x0 = 0; y0 = 0; x1 = static_cast<float>(width_); y1 = static_cast<float>(height_);
        }
        const int sx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        const int sy = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        const int ex = std::min(width_, static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        const int ey = std::min(height_, static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
        if (ex <= sx || ey <= sy) return;
        const int x = sx, y = sy, w = ex - sx, h = ey - sy;
        glDisable(GL_STENCIL_TEST); glEnable(GL_SCISSOR_TEST); glScissor(x, y, w, h);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(compositeProgram_);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, layerTex_);
        glUniform1i(compositeLayer_, 0); glUniform1f(compositeAlpha_, alpha);
        drawCover();
        glDisable(GL_SCISSOR_TEST); glEnable(GL_STENCIL_TEST); glUseProgram(program_); stencilOn_ = true;
        check("Composite fading tile");
    }

    // Purpose: distinguish live-context deletion from confirmed context loss.
    // Invocation: GL-thread eviction/teardown, or after GLSurfaceView has joined on detach.
    // Contract: false makes no GL calls and must follow actual old-context destruction.
    // Verification: context recreation uses the previously host-tested buffer owner.
    void release(bool current) {
        if (current && coverVao_) glDeleteVertexArrays(1, &coverVao_);
        coverVao_ = coverVaoBuffer_ = 0;
        for (auto& pair : items_) {
            if (current && pair.second->vao) glDeleteVertexArrays(1, &pair.second->vao);
            pair.second->vao = 0;
            pair.second->tex = 0;   // tree atlases are owned by sharedTreeTextures_ (deleted below)
            if (current) { pair.second->buffer.release(); pair.second->indices.release(); }
            else { pair.second->buffer.contextLost(); pair.second->indices.contextLost(); }
        }
        items_.clear();
        if(current)for(auto& entry:sharedSurfaceTextures_)glDeleteTextures(1,&entry.second.name);
        sharedSurfaceTextures_.clear();materialTextureBytes_=0;materialTexturesUnavailable_=false;materialReport_.clear();
        if (current) { releaseLayer(); if (compositeProgram_) glDeleteProgram(compositeProgram_); }
        layerFbo_ = layerTex_ = layerDepth_ = compositeProgram_ = 0; layerWidth_ = layerHeight_ = 0;
        if (flyover_) { flyover_->release(current); flyover_.reset(); }
        live_.release(current);
        if (current && buildingProgram_) glDeleteProgram(buildingProgram_);
        buildingProgram_ = 0; buildingsOn_ = false;
        if (current && surfaceProgram_) glDeleteProgram(surfaceProgram_);
        surfaceProgram_ = 0;
        if (current && ambientCube_) glDeleteTextures(1, &ambientCube_);
        ambientCube_ = 0;
        if (current) { if(shadowFbo_)glDeleteFramebuffers(1,&shadowFbo_); if(shadowTex_)glDeleteTextures(1,&shadowTex_); if(shadowDepth_)glDeleteRenderbuffers(1,&shadowDepth_); }
        shadowFbo_=shadowTex_=shadowDepth_=0; shadowAllocated_=0; shadowUnavailable_.clear();
        shadowCalls_.clear(); shadowPoints_.clear(); collectingShadows_=castingShadow_=false;
        ssao_.release(current);ssaoActive_=castingDepth_=false;
        if (current && treeProgram_) glDeleteProgram(treeProgram_);
        if (current && treeVao_) glDeleteVertexArrays(1, &treeVao_);
        treeProgram_ = 0; treeVao_ = 0; treesOn_ = false; astcSupport_ = 0;
        if (current) for (auto& entry : sharedTreeTextures_) glDeleteTextures(1, &entry.second.first);
        sharedTreeTextures_.clear();
        if (current) { cover_.release(); glDeleteVertexArrays(1, &vao_); glDeleteProgram(program_); }
        else cover_.contextLost();
        vao_ = program_ = 0;
        diagnostics.release(current);
    }
    std::size_t uploadedBytes = 0;
    std::size_t directDraws = 0, stencilDraws = 0;   // per frame, reset in begin (perf trace)

private:
    std::array<bool,2> diagnosticUniformSeen_{};
    std::array<std::array<float,14>,2> diagnosticUniforms_{};
    bool diagnosticSample_=false;
    unsigned long long diagnosticGroundDrawn_=0,diagnosticRibbonDrawn_=0,diagnosticRibbonSkipped_=0;
    std::array<float,4> diagnosticFactor_{},diagnosticRoof_{},diagnosticWall_{};
    // Purpose: CPU reference colour using the existing verify_davinci face-centre oracle.
    // Invocation: first resolved building batch in the due frame, once per second.
    // Contract: roof + light-facing wall at base; screen-dependent shadow/SSAO/fog
    // are explicitly neutral, not a claim about a sampled framebuffer fragment.
    // Verification: same sky20Grey centre texels and diffuse/AO equation as host test.
    void diagnosticBuilding(const float* factor) {
        diagnosticSample_=true;std::copy_n(factor,4,diagnosticFactor_.begin());
        const float alt=lighting_.altitude*.017453292519943295f;
        const float attenuation=lighting_.lowAltitudeScale*std::clamp(alt-lighting_.lowAltitudeStart,0.f,lighting_.lowAltitudeSpan);
        const float intensity=lighting_.aoEnabled?ribbonHalf(lighting_.aoIntensity):0;
        for(int face=0;face<2;face++) {
            auto& out=face?diagnosticWall_:diagnosticRoof_;
            const float lambert=std::max(0.f,face?std::cos(alt):std::sin(alt));
            const float ao=face && ribbonHalf(lighting_.aoRadius)>0?1-.5f*intensity:1;
            for(int k=0;k<3;k++) {
                float cube=0;for(int y:{3,4})for(int x:{3,4})cube+=sky20Grey[(face?2:4)*256+(y*8+x)*4+k]/(4.f*255);
                out[k]=factor[k]*(lighting_.enabled?(lighting_.direct[k]*attenuation*lambert+ao*lighting_.ambient[k]*cube)*daVinciExposure(lighting_):1);
            }
            out[3]=factor[3];
        }
    }
    // Purpose: transactional optional passes, including allocation and replay failure.
    // Invocation: SSAO/shadow entry, before the first GL mutation. Contract: restore
    // every touched binding/enable/value and matching CPU state on all exits; no
    // destructor exceptions. Texture units 0..5 are the effects' complete contract.
    // Verification: fault-injected host EGL state and subsequent real map draws.
    struct EffectState {
        TileGpuRenderer& r;
        GLint draw,read,viewport[4],program,active,vao,array,renderbuffer,depthFunc;
        GLint srcRGB,dstRGB,srcAlpha,dstAlpha,tex[6],cube[6];
        GLboolean depth,blend,stencil,scissor,cull,depthMask,colourMask[4];
        GLfloat clear[4],clearDepth;
        bool buildings,trees,stencilCache,maskCache;int coverCache;
        explicit EffectState(TileGpuRenderer& owner):r(owner),buildings(r.buildingsOn_),trees(r.treesOn_),
                stencilCache(r.stencilOn_),maskCache(r.maskOn_),coverCache(r.coverShadow_) {
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);
            glGetIntegerv(GL_VIEWPORT,viewport);glGetIntegerv(GL_CURRENT_PROGRAM,&program);
            glGetIntegerv(GL_ACTIVE_TEXTURE,&active);glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao);
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&array);glGetIntegerv(GL_RENDERBUFFER_BINDING,&renderbuffer);
            glGetIntegerv(GL_DEPTH_FUNC,&depthFunc);glGetBooleanv(GL_DEPTH_WRITEMASK,&depthMask);
            glGetBooleanv(GL_COLOR_WRITEMASK,colourMask);glGetFloatv(GL_COLOR_CLEAR_VALUE,clear);glGetFloatv(GL_DEPTH_CLEAR_VALUE,&clearDepth);
            glGetIntegerv(GL_BLEND_SRC_RGB,&srcRGB);glGetIntegerv(GL_BLEND_DST_RGB,&dstRGB);
            glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcAlpha);glGetIntegerv(GL_BLEND_DST_ALPHA,&dstAlpha);
            depth=glIsEnabled(GL_DEPTH_TEST);blend=glIsEnabled(GL_BLEND);stencil=glIsEnabled(GL_STENCIL_TEST);
            scissor=glIsEnabled(GL_SCISSOR_TEST);cull=glIsEnabled(GL_CULL_FACE);
            for(int i=0;i<6;i++){glActiveTexture(GL_TEXTURE0+i);glGetIntegerv(GL_TEXTURE_BINDING_2D,tex+i);glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP,cube+i);}
            glActiveTexture(active);
        }
        ~EffectState() {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);glBindFramebuffer(GL_READ_FRAMEBUFFER,read);
            glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);glUseProgram(program);
            glBindVertexArray(vao);glBindBuffer(GL_ARRAY_BUFFER,array);glBindRenderbuffer(GL_RENDERBUFFER,renderbuffer);
            glDepthFunc(depthFunc);glDepthMask(depthMask);glColorMask(colourMask[0],colourMask[1],colourMask[2],colourMask[3]);
            glClearColor(clear[0],clear[1],clear[2],clear[3]);glClearDepthf(clearDepth);
            glBlendFuncSeparate(srcRGB,dstRGB,srcAlpha,dstAlpha);
            auto enable=[](GLenum cap,GLboolean value){if(value)glEnable(cap);else glDisable(cap);};
            enable(GL_DEPTH_TEST,depth);enable(GL_BLEND,blend);enable(GL_STENCIL_TEST,stencil);enable(GL_SCISSOR_TEST,scissor);enable(GL_CULL_FACE,cull);
            for(int i=0;i<6;i++){glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_2D,glIsTexture(tex[i])?tex[i]:0);glBindTexture(GL_TEXTURE_CUBE_MAP,glIsTexture(cube[i])?cube[i]:0);}
            glActiveTexture(active);
            r.buildingsOn_=buildings;r.treesOn_=trees;r.stencilOn_=stencilCache;r.maskOn_=maskCache;r.coverShadow_=coverCache;
        }
    };
    DaVinciSsao ssao_;
    std::string ssaoReport_;
    bool ssaoActive_=false,castingDepth_=false;
    std::array<float,3> ssaoTint_{};
    bool collectingShadows_=false, collectingDepth_=false, castingShadow_=false;
    float shadowIntensity_=0, shadowExponent_=-50, shadowFadeStart_=1.5f, shadowFadeSpan_=.5f;
    float shadowMatrix_[16]={};
    int shadowSize_=1, shadowAllocated_=0;
    std::string shadowUnavailable_, shadowReport_;
public:
    // Returns the shadow-disable reason once (empty otherwise) for the Java diagnostics log.
    std::string takeShadowReport() { std::string r; r.swap(shadowReport_); return r; }
    // Purpose: include Java-driven optional preparation/receiver sequences in the
    // same state transaction as native effects. Invocation: GL-thread JNI wrapper.
    // Contract: balanced scopes; programming-contract exceptions remain exceptions.
    // Verification: host failure probe and JNI/Java syntax, no per-surface snapshot.
    void saveOptionalState() { optionalStates_.emplace_back(new EffectState(*this)); }
    void restoreOptionalState(bool failed) {
        if(optionalStates_.empty())throw std::invalid_argument("Unbalanced optional GL scope");
        if(failed) {
            while(diagnostics.getError()!=GL_NO_ERROR){}
            collectingShadows_=castingShadow_=castingDepth_=false;
            shadowCalls_.clear();shadowPoints_.clear();
        }
        optionalStates_.pop_back();
    }
private:
    std::vector<std::unique_ptr<EffectState>> optionalStates_;
    GLuint shadowFbo_=0, shadowTex_=0, shadowDepth_=0;
    void releaseShadowTarget() {
        if(shadowFbo_)glDeleteFramebuffers(1,&shadowFbo_);
        if(shadowTex_)glDeleteTextures(1,&shadowTex_);
        if(shadowDepth_)glDeleteRenderbuffers(1,&shadowDepth_);
        shadowFbo_=shadowTex_=shadowDepth_=0;shadowAllocated_=0;
    }
    // Purpose: retained typed submissions, without per-pass closure allocation.
    // Invocation: depth/light collectors. Contract: IDs stay pinned for this frame;
    // SSAO never gathers light-fit bounds; tree local corners are cached per mesh.
    // Verification: existing five-pass and shadow real-geometry host probes.
    struct Submission { int kind;std::uint64_t id,instances;float tx,ty,unit,lift,radius;bool terrain;std::array<float,4> clip; };
    std::vector<Submission> shadowCalls_;
    void replaySubmissions() {
        const float zero[4]={};
        for(const auto& s:shadowCalls_) {
            if(s.kind==0)drawBuildings(s.id,s.tx,s.ty,s.unit,s.lift);
            else if(s.kind==1)drawDetailed(s.id,s.tx,s.ty,s.unit,s.clip.data(),s.radius,0xffffffff,zero,zero);
            else drawTrees(s.id,s.instances,s.tx,s.ty,s.unit,s.lift,false,s.terrain);
        }
    }
    std::vector<std::array<float,3>> shadowPoints_;
    // Purpose: one float projected-depth attachment, no blur or secondary shadow pass.
    // Invocation: finishShadows on size change. Contract: GL-thread/context ownership;
    // framebuffer completeness is mandatory, never silently substitute low precision.
    // Verification: host EGL allocation/readback; phone extension support separate.
    void ensureShadowTarget() {
        if(shadowAllocated_==shadowSize_)return;
        GLint maxSize=0; glGetIntegerv(GL_MAX_TEXTURE_SIZE,&maxSize);
        if(shadowSize_>maxSize)throw std::runtime_error("Shadow target exceeds GPU limit");
        if(!shadowTex_)glGenTextures(1,&shadowTex_);
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D,shadowTex_);
        glTexImage2D(GL_TEXTURE_2D,0,GL_R32F,shadowSize_,shadowSize_,0,GL_RED,GL_FLOAT,nullptr);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST); glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        if(!shadowDepth_)glGenRenderbuffers(1,&shadowDepth_);
        glBindRenderbuffer(GL_RENDERBUFFER,shadowDepth_); glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH_COMPONENT24,shadowSize_,shadowSize_);
        if(!shadowFbo_)glGenFramebuffers(1,&shadowFbo_);
        glBindFramebuffer(GL_FRAMEBUFFER,shadowFbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,shadowTex_,0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,shadowDepth_);
        if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)throw std::runtime_error("Float shadow framebuffer unavailable");
        shadowAllocated_=shadowSize_;
    }
    void applyShadow(GLuint program) {
        glUniformMatrix4fv(glGetUniformLocation(program,"uShadowMatrix"),1,GL_FALSE,shadowMatrix_);
        glUniform2f(glGetUniformLocation(program,"uWorldScale"),width_*.5f,height_*.5f);
        const float ey=-distance_*std::sin(pitch_);
        glUniform3f(glGetUniformLocation(program,"uShadowEye"),std::sin(bearing_)*ey,std::cos(bearing_)*ey,distance_*std::cos(pitch_));
        glUniform1i(glGetUniformLocation(program,"uShadowPass"),castingDepth_?2:castingShadow_?1:0);
        glUniform1f(glGetUniformLocation(program,"uCameraFar"),farPlane_);
        glUniform1f(glGetUniformLocation(program,"uShadowMetric"),lighting_.worldMetresPerPixel);
        glUniform4f(glGetUniformLocation(program,"uShadowStyle"),castingShadow_?0:ribbonHalf(shadowIntensity_),1,
                    ribbonHalf(shadowFadeStart_*distance_*lighting_.worldMetresPerPixel),
                    ribbonHalf(shadowFadeSpan_*distance_*lighting_.worldMetresPerPixel));
        glUniform1f(glGetUniformLocation(program,"uShadowExponent"),shadowExponent_);
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D,castingShadow_?0:shadowTex_);
        glUniform1i(glGetUniformLocation(program,"uShadowTexture"),2); glActiveTexture(GL_TEXTURE0);
    }
    DaVinciLighting lighting_;
    bool lightingUnavailable_=false,aoUnavailable_=false,fogUnavailable_=false,ribbonUnavailable_=false;
    GLuint ambientCube_ = 0;
    // Purpose: share the six actual 8x8 sky20Grey faces between both 3D programs.
    // Invocation: GL draw, once per context for upload, then uniforms only.
    // Contract: texture unit1; linear filtering, clamp edges, native face order.
    // Lifetime: release with context; MAP program and vertex bytes untouched.
    // Verification: six manifest SHA-1 matches and host GLES rendering.
    void applyDaVinciLighting(GLuint program) {
        // Sampler types remain active at link time even in the depth branch;
        // initialize disjoint units before skipping receiver work on a fresh context.
        glUniform1i(glGetUniformLocation(program,"uAmbientCube"),1);
        glUniform1i(glGetUniformLocation(program,"uSSAO"),3);
        if(castingDepth_ || castingShadow_)return; // producer shaders do no receiver lighting/texture work
        glUniform1i(glGetUniformLocation(program,"uLightingEnabled"),lighting_.enabled?1:0);
        if(!lighting_.enabled){
            if(diagnostics.active){int p=program==buildingProgram_?1:0;diagnosticUniformSeen_[p]=true;diagnosticUniforms_[p].fill(0);}
            glUniform3f(glGetUniformLocation(program,"uFog"),0,0,height_);return;
        }
        if (!ambientCube_) {
            glGenTextures(1, &ambientCube_);
            glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_CUBE_MAP, ambientCube_);
            for (int face = 0; face < 6; ++face)
                glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGBA8, 8, 8, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, sky20Grey + face * 256);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        }
        const float az = lighting_.azimuth * 0.017453292519943295f;
        const float alt = lighting_.altitude * 0.017453292519943295f;
        glUniform3f(glGetUniformLocation(program,"uLightDirection"), std::sin(az)*std::cos(alt),
                    std::cos(az)*std::cos(alt), std::sin(alt));
        // Purpose: native low-altitude attenuation before upload, direct light only.
        // Invocation: live per-tile lighting. Contract: radians; day specular is zero.
        // Verification: boundary formula and real shader host tests.
        const float attenuation=lighting_.lowAltitudeScale*std::clamp(alt-lighting_.lowAltitudeStart,0.f,lighting_.lowAltitudeSpan);
        glUniform3f(glGetUniformLocation(program,"uLightColour"),lighting_.direct[0]*attenuation,
                    lighting_.direct[1]*attenuation,lighting_.direct[2]*attenuation);
        glUniform3fv(glGetUniformLocation(program,"uAmbientColour"),1,lighting_.ambient.data());
        glUniform2f(glGetUniformLocation(program,"uSunRotation"),std::cos(az),std::sin(az));
        glUniform2f(glGetUniformLocation(program,"uGroundAO"),ribbonHalf(lighting_.aoRadius),
                    lighting_.aoEnabled ? ribbonHalf(lighting_.aoIntensity) : 0.f);
        glUniform1i(glGetUniformLocation(program,"uLightingEnabled"),lighting_.enabled ? 1 : 0);
        glUniform1f(glGetUniformLocation(program,"uExposure"),daVinciExposure(lighting_));
        glUniform1i(glGetUniformLocation(program,"uSSAOEnabled"),ssaoActive_ && !castingShadow_ && !castingDepth_?1:0);
        glUniform2f(glGetUniformLocation(program,"uRenderSize"),width_,height_);
        glUniform3fv(glGetUniformLocation(program,"uSSAOTint"),1,ssaoTint_.data());
        glActiveTexture(GL_TEXTURE3);glBindTexture(GL_TEXTURE_2D,ssaoActive_ && !castingDepth_?ssao_.result():0);
        glUniform1i(glGetUniformLocation(program,"uSSAO"),3);
        // Purpose: use the projection's own clip planes and half-upload fog contract.
        // Invocation: 3D only. Contract: no independent near/far approximation and
        // no planar atmosphere. Verification: shared camera equations and host GLES.
        const float boundary=daVinciFogBoundary(pitch_,kFovDeg*.017453292519943295f,farPlane_,distance_*std::cos(pitch_));
        const float start=daVinciFogStart(nearPlane_,farPlane_,lighting_.fogRangeK);
        const bool fog=lighting_.fogEnabled && boundary<1 && start<1;
        if(diagnostics.active) {
            const int p=program==buildingProgram_?1:0;diagnosticUniformSeen_[p]=true;
            diagnosticUniforms_[p]={lighting_.direct[0]*attenuation,lighting_.direct[1]*attenuation,lighting_.direct[2]*attenuation,
                lighting_.ambient[0],lighting_.ambient[1],lighting_.ambient[2],lighting_.azimuth,lighting_.altitude,attenuation,
                ribbonHalf(lighting_.aoRadius),lighting_.aoEnabled?ribbonHalf(lighting_.aoIntensity):0.f,lighting_.enabled?1.f:0.f,
                fog?1-boundary:0,fog?start/(1-start):0};
        }
        glUniform3f(glGetUniformLocation(program,"uFog"),fog?1-boundary:0,fog?start/(1-start):0,height_);
        glUniform3fv(glGetUniformLocation(program,"uSkyTop"),1,lighting_.skyTop.data());
        glUniform3fv(glGetUniformLocation(program,"uSkyBottom"),1,lighting_.skyBottom.data());
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_CUBE_MAP,ambientCube_);
        glUniform1i(glGetUniformLocation(program,"uAmbientCube"),1);
        glActiveTexture(GL_TEXTURE0);
    }
    float pitch_ = 0.f, bearing_ = 0.f, distance_ = 1.f, mvp_[16] = {}, mvpNdc_[16] = {};
    float nearPlane_=0,farPlane_=0;
    std::unique_ptr<FlyoverScene> flyover_;
    LiveFlyover live_;
    GLint mvpLoc_ = -1;
    // Builds mvp_ (flat px -> clip) and mvpNdc_ = mvp_ * scale(w/2, h/2, 1) (flat NDC + px height -> clip).
    void buildCamera(int width, int height) {
        const float half = 0.5f * kFovDeg * 3.14159265f / 180.f, t = 1.f / std::tan(half);
        distance_ = (height * 0.5f) / std::tan(half);
        const float aspect = static_cast<float>(width) / height, n = distance_ * 0.02f, f = distance_ * 12.f;
        nearPlane_=n;farPlane_=f;
        float P[16] = {}; P[0] = t / aspect; P[5] = t; P[10] = (f + n) / (n - f); P[11] = -1.f; P[14] = 2.f * f * n / (n - f);
        const float c = std::cos(pitch_), s = std::sin(pitch_);
        // view = translate(0,0,-D) * rotateX(-pitch): y' = y c + z s, z' = -y s + z c - D
        float T[16] = {1,0,0,0, 0,c,-s,0, 0,s,c,0, 0,0,-distance_,1};
        const float cb = std::cos(bearing_), sb = std::sin(bearing_);
        const float Rz[16] = {cb,sb,0,0, -sb,cb,0,0, 0,0,1,0, 0,0,0,1};   // rotateZ(bearing), column-major
        float V[16]; multiply(T, Rz, V);
        multiply(P, V, mvp_);
        float S[16] = {width * 0.5f,0,0,0, 0,height * 0.5f,0,0, 0,0,1,0, 0,0,0,1};
        multiply(mvp_, S, mvpNdc_);
    }
    static void multiply(const float* a, const float* b, float* o) {   // column-major o = a * b
        for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row) {
            float sum = 0; for (int k = 0; k < 4; ++k) sum += a[k * 4 + row] * b[col * 4 + k];
            o[col * 4 + row] = sum;
        }
    }
    // Screen-space (bottom-left origin) bounds of a tile clip rectangle under the pitched camera; false if any corner
    // is at/behind the camera plane.
    bool projectedBounds(float tx, float ty, float unit, const float* clip, float& x0, float& y0, float& x1, float& y1) const {
        float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f;
        for (int i = 0; i < 4; ++i) {
            const float u = (i & 1) ? clip[2] : clip[0], v = (i & 2) ? clip[3] : clip[1];
            const float nx = u * 2 * unit / width_ + 2 * tx / width_ - 1, ny = v * 2 * unit / height_ + 1 - 2 * ty / height_;
            const float cx = mvpNdc_[0] * nx + mvpNdc_[4] * ny + mvpNdc_[12];
            const float cy = mvpNdc_[1] * nx + mvpNdc_[5] * ny + mvpNdc_[13];
            const float cw = mvpNdc_[3] * nx + mvpNdc_[7] * ny + mvpNdc_[15];
            if (cw <= 1e-4f) return false;
            const float sx = (cx / cw * 0.5f + 0.5f) * width_, sy = (cy / cw * 0.5f + 0.5f) * height_;
            mnx = std::min(mnx, sx); mxx = std::max(mxx, sx); mny = std::min(mny, sy); mxy = std::max(mxy, sy);
        }
        x0 = mnx; y0 = mny; x1 = mxx; y1 = mxy; return true;
    }
    static constexpr std::size_t kStride = 12;
    struct Item {
        explicit Item(bool value) : buffer(GL_ARRAY_BUFFER), indices(GL_ELEMENT_ARRAY_BUFFER), stroke(value) {}
        RetainedGpuBuffer buffer; RetainedGpuBuffer indices; bool stroke; bool indexed = false;
        bool building = false;   // 12-byte building vertices (bldg142.hpp), drawn only by drawBuildings
        bool absolute = false;   // optional source-Z building/instance layout
        bool surface = false;    // float XYZ/expansion/face normal, drawDetailed only
        bool ribbon=false,ribbonTextured=true;
        std::vector<std::uint8_t> ribbonSource;
        float ribbonRadius=0,ribbonVScale=1,ribbonElevation=0,ribbonEpsilon=1e-10f;
        int textureWidth=0,textureHeight=0;
        std::vector<std::uint64_t> materials;
        std::array<float,6> bounds{}; bool boundsReady=false;
        std::unordered_map<std::uint64_t,std::vector<std::array<float,3>>> treeShadowPoints;
        GLuint surfaceTex=0; bool hasMaterial=false;
        std::uint64_t surfaceKey=0;
        std::array<float,4> factor{1,1,1,1};
        float ssao=1;
        std::vector<std::array<unsigned, 3>> batches; // first vertex, count, material palette index
        bool tree = false, treeInstances = false;   // iOS tree mesh (28 B/vertex) / instances (24 B), drawTrees only
        std::vector<std::uint8_t> astc; GLuint tex = 0;   // tree mesh atlas (.astc file) and its lazily made texture
        std::uint64_t texKey = 0;                          // FNV-1a of the atlas bytes: key into sharedTreeTextures_
        GLenum indexType = 0; GLsizei count = 0;
        GLuint vao = 0, vaoBuffer = 0, vaoIndices = 0;   // per-mesh vertex array (perf, 2026-12-01)
    };
    // Purpose: cache conservative source-space bounds once per immutable GPU item.
    // Invocation: first shadow collection. Contract: source XYZ, not camera-clipped
    // screen depth; instance transforms are applied separately. Verification: host mesh.
    std::array<float,6> itemBounds(Item& item) {
        if(item.boundsReady)return item.bounds;
        auto& b=item.bounds; b={INFINITY,INFINITY,INFINITY,-INFINITY,-INFINITY,-INFINITY};
        const auto& data=item.buffer.data(); const unsigned stride=item.surface?44:item.tree?28:item.absolute?32:12;
        for(std::size_t off=0;off<data.size();off+=stride) {
            float p[3];
            if(item.building) {
                std::int16_t xy[2]; std::memcpy(xy,data.data()+off,4); p[0]=xy[0]/16384.f;p[1]=xy[1]/16384.f;
                if(item.absolute)std::memcpy(p+2,data.data()+off+12,4);
                else {std::uint16_t h;std::memcpy(&h,data.data()+off+4,2);p[2]=h;}
            } else std::memcpy(p,data.data()+off,12);
            for(int k=0;k<3;++k){b[k]=std::min(b[k],p[k]);b[k+3]=std::max(b[k+3],p[k]);}
        }
        item.boundsReady=true;return b;
    }
    void shadowBounds(Item& item,float tx,float ty,float unit,float zScale,float radius=0) {
        const auto b=itemBounds(item);
        // Collection must bound the same live elevation used by the ribbon vertex
        // shader; default0 and every non-ribbon retain their exact prior bounds.
        const float elevation=item.ribbon?item.ribbonElevation:0;
        for(int c=0;c<8;++c)shadowPoints_.push_back({tx-width_*.5f+(b[(c&1)?3:0]+((c&1)?radius:-radius))*unit,
            height_*.5f-ty+(b[(c&2)?4:1]+((c&2)?radius:-radius))*unit,(b[(c&4)?5:2]+elevation+(item.ribbon?((c&4)?radius:-radius):0))*zScale});
    }
    // Per-mesh VAO (Claude 2026-12-01, perf): the vertex layout (3 attribute enables + 3 attribute pointers + 2 buffer
    // binds) used to be re-specified on EVERY draw (~170 draws/frame). Now it is recorded once per mesh and each draw
    // binds one VAO. Rebuilt if the retained buffer name changes (context recreation). Every raw bind() must run with
    // the VAO it is meant to modify bound, hence drawCover() for the shared quad.
    void geometry(Item& item, bool draw = true) {
        const GLuint buffer = item.buffer.name(), indices = item.indexed ? item.indices.name() : 0;
        if (item.vao == 0 || item.vaoBuffer != buffer || item.vaoIndices != indices) {
            if (item.vao == 0) glGenVertexArrays(1, &item.vao);
            glBindVertexArray(item.vao);
            if (item.surface) bindSurface(buffer); else if (item.building) bindBuilding(buffer, item.absolute); else bind(buffer);
            if (item.indexed) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices);
            item.vaoBuffer = buffer; item.vaoIndices = indices;
        } else glBindVertexArray(item.vao);
        if (!draw) return;
        diagnostics.count(item.count/3);
        if (item.indexed) glDrawElements(GL_TRIANGLES, item.count, item.indexType, nullptr);
        else glDrawArrays(GL_TRIANGLES, 0, item.count);
    }
    void drawCover() {
        const GLuint buffer = cover_.name();
        if (coverVao_ == 0 || coverVaoBuffer_ != buffer) {
            if (coverVao_ == 0) glGenVertexArrays(1, &coverVao_);
            glBindVertexArray(coverVao_);
            bind(buffer);
            coverVaoBuffer_ = buffer;
        } else glBindVertexArray(coverVao_);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        diagnostics.count(2);
    }
    GLuint coverVao_ = 0, coverVaoBuffer_ = 0;
    static constexpr std::size_t kBuildingStride = 12;
    GLuint buildingProgram_ = 0; GLint buildingTransform_ = -1, buildingLift_ = -1, buildingMVP_ = -1, buildingDist_ = -1;
    GLint buildingAbsolute_ = -1;
    GLint buildingAlbedo_ = -1;
    bool buildingsOn_ = false;
    static constexpr std::size_t kTreeStride = 28, kTreeInstanceStride = 24;
    GLuint treeProgram_ = 0, treeVao_ = 0; GLint treeTransform_ = -1, treeLift_ = -1, treeMVP_ = -1, treeDist_ = -1, treeUseTex_ = -1;
    GLint treeTerrain_ = -1;
    bool treesOn_ = false;
    // Purpose: upload a tree mesh's ASTC 8x8 atlas once (lazily, GL thread). Contract: file = 16-byte .astc header
    // (magic 13 AB A1 5C, block 8x8x1, 24-bit LE w/h/d) + blocks; false (draw untextured colour) if the GPU lacks ASTC
    // LDR, the header is invalid, or the upload fails - the bytes are then dropped so it is not retried every frame.
    // One GL texture per distinct atlas (2026-12-04): the 3 LOD meshes of a model share the same atlas bytes, so they
    // share one upload (was up to 3 copies). Reference-counted; released with the last mesh or on context release.
    std::unordered_map<std::uint64_t, std::pair<GLuint, int>> sharedTreeTextures_;
    struct SurfaceTexture { GLuint name; unsigned references; std::size_t bytes; };
    std::unordered_map<std::uint64_t,SurfaceTexture> sharedSurfaceTextures_;
    std::size_t materialTextureBytes_=0;
    bool materialTexturesUnavailable_=false;
    std::string materialReport_;
    void dropSurfaceTexture(Item& item) {
        auto it=sharedSurfaceTextures_.find(item.surfaceKey);
        if(it!=sharedSurfaceTextures_.end() && --it->second.references==0) {
            materialTextureBytes_-=it->second.bytes;glDeleteTextures(1,&it->second.name);sharedSurfaceTextures_.erase(it);
        }
        item.surfaceTex=0;item.surfaceKey=0;
    }
    void dropTreeTexture(Item& item) {
        if (!item.tex) return;
        auto it = sharedTreeTextures_.find(item.texKey);
        if (it != sharedTreeTextures_.end() && --it->second.second <= 0) { glDeleteTextures(1, &it->second.first); sharedTreeTextures_.erase(it); }
        item.tex = 0; item.texKey = 0;
    }
    bool treeTexture(Item& item) {
        if (item.tex) return true;
        if (item.astc.size() < 16) return false;
        std::uint64_t key = 1469598103934665603ull;
        for (auto b : item.astc) key = (key ^ b) * 1099511628211ull;
        if (auto found = sharedTreeTextures_.find(key); found != sharedTreeTextures_.end()) {
            item.tex = found->second.first; item.texKey = key; ++found->second.second;
            item.astc.clear(); item.astc.shrink_to_fit();
            return true;
        }
        if (astcSupport_ == 0) {
            const char* ext = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
            const char* ver = reinterpret_cast<const char*>(glGetString(GL_VERSION));
            const bool es32 = ver && (std::strstr(ver, "OpenGL ES 3.2") != nullptr);
            astcSupport_ = (es32 || (ext && std::strstr(ext, "GL_KHR_texture_compression_astc_ldr"))) ? 1 : -1;
        }
        const auto* h = item.astc.data();
        const auto le24 = [h](int o) { return int(h[o]) | (int(h[o + 1]) << 8) | (int(h[o + 2]) << 16); };
        const int w = le24(7), ht = le24(10);
        const bool valid = h[0] == 0x13 && h[1] == 0xAB && h[2] == 0xA1 && h[3] == 0x5C && h[4] == 8 && h[5] == 8 && h[6] == 1
            && w > 0 && ht > 0 && item.astc.size() == 16 + std::size_t((w + 7) / 8) * std::size_t((ht + 7) / 8) * 16;
        if (astcSupport_ < 0 || !valid) { item.astc.clear(); item.astc.shrink_to_fit(); return false; }
        while (diagnostics.getError() != GL_NO_ERROR) {}
        glGenTextures(1, &item.tex);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, item.tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x93B7 /* GL_COMPRESSED_RGBA_ASTC_8x8_KHR */, w, ht, 0,
                               static_cast<GLsizei>(item.astc.size() - 16), item.astc.data() + 16);
        if (diagnostics.getError() != GL_NO_ERROR) { glDeleteTextures(1, &item.tex); item.tex = 0; item.astc.clear(); item.astc.shrink_to_fit(); return false; }
        uploadedBytes += item.astc.size() - 16;
        item.texKey = key; sharedTreeTextures_[key] = {item.tex, 1};
        item.astc.clear(); item.astc.shrink_to_fit();   // uploaded; the CPU copy is no longer needed
        return true;
    }
    int astcSupport_ = 0;   // 0 unknown, 1 yes, -1 no
    void ensureTreeProgram() {
        if (treeProgram_) return;
        const std::string vertex = std::string(R"(#version 300 es
layout(location=0) in vec3 aPos;      // model units, z up
layout(location=1) in vec4 aNormal;   // snorm8
layout(location=2) in vec4 aColour;   // unorm8 rgb
layout(location=3) in vec2 iXY;       // tile units, y up
layout(location=4) in vec4 iYawScale; // yaw radians, sx, sy, sz (tile units)
layout(location=5) in vec2 aUV;       // atlas uv (TreeAssets.atlas)
layout(location=6) in float iZ;       // source absolute base, tile units
uniform int uTerrain;
uniform vec4 uTransform;
uniform float uLift;   // tile-unit height -> k (= unit px / camera distance)
uniform mat4 uMVP;
uniform float uDist;
out vec3 vColour;
out vec2 vUV;
out float vTex;
)") + daVinciShadowVertex + R"(
void main() {
    float c = cos(iYawScale.x), s = sin(iYawScale.x);
    vec2 q = aPos.xy * iYawScale.yz;
    vec2 tile = iXY + vec2(c * q.x - s * q.y, s * q.x + c * q.y);
    vec2 ndc = tile * uTransform.xy + uTransform.zw;
    float k = uTerrain != 0 ? (iZ + aPos.z * iYawScale.w) * uLift : min(aPos.z * iYawScale.w * uLift, 0.9);
    if(uShadowPass==0) {
        vec3 n = normalize(vec3(c * aNormal.x - s * aNormal.y, s * aNormal.x + c * aNormal.y, aNormal.z));
        float light = 0.62 + 0.38 * max(dot(n, normalize(vec3(-0.35, 0.45, 0.82))), 0.0);   // ours
        vColour = aColour.rgb * light;
    } else vColour=vec3(0);
    vUV = aUV; vTex = aNormal.w;
    vec4 world=vec4(ndc,k*uDist,1.0);
    gl_Position = shadowPosition(world,uMVP*world);
})";
        const std::string fragment = std::string(R"(#version 300 es
precision mediump float;
in vec3 vColour;
in vec2 vUV;
in float vTex;
uniform sampler2D uTex;
uniform float uUseTex;
out vec4 colour;
)") + daVinciShadowFragment + R"(
void main() {
    if(uShadowPass!=0){colour=vec4(uShadowPass==2?vLinearDepth:vShadow.z);return;}
    // Textured parts: DvMt texture 0 x material colour x our light (vColour = colour x light). Tree textures are pure
    // grey (saturation 0, 43/43), so the material colour is what makes them green; landmarks get white (TreeAssets).
    colour = (vTex * uUseTex > 0.5) ? vec4(texture(uTex, vUV).rgb * vColour, 1.0) : vec4(vColour, 1.0);
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex.c_str()), fs = 0;
        try { fs = shader(GL_FRAGMENT_SHADER, fragment.c_str()); } catch (...) { glDeleteShader(vs); throw; }
        treeProgram_ = glCreateProgram();
        glAttachShader(treeProgram_, vs); glAttachShader(treeProgram_, fs); glLinkProgram(treeProgram_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(treeProgram_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char, 4096> log{}; glGetProgramInfoLog(treeProgram_, log.size(), nullptr, log.data());
            glDeleteProgram(treeProgram_); treeProgram_ = 0;
            throw std::runtime_error(std::string("Tree program link: ") + log.data());
        }
        treeTransform_ = glGetUniformLocation(treeProgram_, "uTransform");
        treeLift_ = glGetUniformLocation(treeProgram_, "uLift");
        treeMVP_ = glGetUniformLocation(treeProgram_, "uMVP");
        treeDist_ = glGetUniformLocation(treeProgram_, "uDist");
        treeUseTex_ = glGetUniformLocation(treeProgram_, "uUseTex");
        treeTerrain_ = glGetUniformLocation(treeProgram_, "uTerrain");
        glUseProgram(treeProgram_); glUniform1i(glGetUniformLocation(treeProgram_, "uTex"), 0);
        if (treeUseTex_ < 0 || treeTransform_ < 0 || treeLift_ < 0 || treeMVP_ < 0 || treeDist_ < 0) throw std::runtime_error("Missing tree uniform");
    }
    GLuint surfaceProgram_ = 0;
    GLint surfaceMVP_ = -1, surfaceTransform_ = -1, surfaceUnit_ = -1, surfaceRadius_ = -1;
    GLint surfaceClip_ = -1, surfaceColour_ = -1, surfaceStripe_ = -1, surfaceSteep_ = -1;
    // Purpose: dedicated float surface shader; buildings keep their existing format.
    // Contract: shared native diffuse/ambient/AO model; optional steepness keys are
    // retained but default off because the native scene disables stylized shading.
    // Invocation: first detailed upload; lifecycle follows the native GL owner.
    // Verification: host GLES compilation and real mesh readback.
    void ensureSurfaceProgram() {
        if (surfaceProgram_) return;
        const std::string vertex = std::string(R"(#version 300 es
layout(location=0) in vec3 aPosition;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec3 aExpansion;
layout(location=3) in vec2 aUV;
uniform mat4 uMVP;
uniform vec4 uTransform;
uniform float uUnit, uRadius;
uniform highp int uRibbon;
uniform float uRibbonVScale, uRibbonElevation;
out highp vec2 vTile;
out highp vec3 vExpansion;
out highp vec3 vNormal;
out highp vec2 vUV;
)") + daVinciShadowVertex + daVinciVertexShader + R"(
void main() {
    vTile = aPosition.xy + aExpansion.xy * uRadius;
    vExpansion = aExpansion; vNormal = uShadowPass==0?daVinciVertex(aNormal):vec3(0,0,1);
    vUV = uRibbon!=0 ? vec2(aUV.x,aUV.y*uRibbonVScale) : aUV;
    vec4 world=vec4(vTile*uTransform.xy+uTransform.zw,(aPosition.z+(uRibbon!=0?uRibbonElevation+aExpansion.z*uRadius:0.0))*uUnit,1.0);
    gl_Position = shadowPosition(world,uMVP*world);
})";
        const std::string fragment = std::string(R"(#version 300 es
precision highp float;
in vec2 vTile;
in vec3 vExpansion;
in vec3 vNormal;
in highp vec2 vUV;
uniform highp sampler2D uDiffuse;
uniform int uDiffuseEnabled;
uniform highp int uRibbon;
uniform vec4 uClip, uColour;
uniform vec3 uSteep;
out vec4 colour;
)" ) + daVinciShadowFragment + daVinciShader + R"(
void main() {
    if (vTile.x < uClip.x || vTile.y < uClip.y || vTile.x >= uClip.z || vTile.y >= uClip.w) discard;
    if (uRibbon==0 && vExpansion.z > 0.5 && dot(vExpansion.xy,vExpansion.xy) > 1.0) discard;
    if(uShadowPass!=0){colour=vec4(uShadowPass==2?vLinearDepth:vShadow.z);return;}
    float light = 1.0;
    if (uSteep.z > uSteep.y) {
        float s = clamp(1.0-vNormal.z,0.0,1.0);
        float t = clamp((s-uSteep.y)/(uSteep.z-uSteep.y),0.0,1.0);
        light *= 1.0-uSteep.x*t;
    }
    // ribbon_fragment consumes RED as a scalar for all four material channels.
    vec4 sampleColour=uDiffuseEnabled!=0?texture(uDiffuse,vUV):vec4(1.0);
    vec4 albedo=uColour*(uRibbon!=0?vec4(sampleColour.r):sampleColour);
    colour = daVinciFog(vec4(albedo.rgb * daVinciLight(vNormal,0.0) * light,albedo.a));
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex.c_str()), fs = 0;
        try { fs = shader(GL_FRAGMENT_SHADER, fragment.c_str()); } catch (...) { glDeleteShader(vs); throw; }
        surfaceProgram_ = glCreateProgram();
        glAttachShader(surfaceProgram_, vs); glAttachShader(surfaceProgram_, fs); glLinkProgram(surfaceProgram_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(surfaceProgram_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char,4096> log{}; glGetProgramInfoLog(surfaceProgram_, log.size(), nullptr, log.data());
            glDeleteProgram(surfaceProgram_); surfaceProgram_ = 0;
            throw std::runtime_error(std::string("Detailed surface program: ")+log.data());
        }
        surfaceMVP_ = glGetUniformLocation(surfaceProgram_, "uMVP");
        surfaceTransform_ = glGetUniformLocation(surfaceProgram_, "uTransform");
        surfaceUnit_ = glGetUniformLocation(surfaceProgram_, "uUnit");
        surfaceRadius_ = glGetUniformLocation(surfaceProgram_, "uRadius");
        surfaceClip_ = glGetUniformLocation(surfaceProgram_, "uClip");
        surfaceColour_ = glGetUniformLocation(surfaceProgram_, "uColour");
        surfaceStripe_ = glGetUniformLocation(surfaceProgram_, "uStripe");
        surfaceSteep_ = glGetUniformLocation(surfaceProgram_, "uSteep");
    }
    static void bindSurface(GLuint name) {
        glBindBuffer(GL_ARRAY_BUFFER, name);
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 44, nullptr);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 44, reinterpret_cast<void*>(24));
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 44, reinterpret_cast<void*>(12));
        glEnableVertexAttribArray(3);glVertexAttribPointer(3,2,GL_FLOAT,GL_FALSE,44,reinterpret_cast<void*>(36));
    }
    void ensureBuildingProgram() {
        if (buildingProgram_) return;
        const std::string vertex = std::string(R"(#version 300 es
layout(location=0) in vec2 aPosition;   // int16, tile units * 16384, y up
layout(location=1) in float aHeight;    // uint16 decimetres
layout(location=2) in vec4 aColour;     // unorm8 rgb + pad
layout(location=3) in vec3 aNormal;
layout(location=4) in float aBase;
uniform int uAbsolute; // aHeight is float tile-local absolute Z when enabled
uniform vec4 uTransform;
uniform float uLift;
uniform mat4 uMVP;    // map camera (Claude 2026-12-01 pitch)
uniform float uDist;  // camera distance in px; height px = k * uDist (k = old lift, still clamped to 0.9)
out vec3 vColour;
out highp vec3 vNormal;
out highp float vGroundDistance;
)") + daVinciShadowVertex + daVinciVertexShader + R"(
void main() {
    vec2 ndc = (aPosition / 16384.0) * uTransform.xy + uTransform.zw;
    float k = uAbsolute != 0 ? aHeight * uLift : min(aHeight * uLift, 0.9);
    vColour = aColour.rgb;
    vNormal = uShadowPass==0?daVinciVertex(aNormal):vec3(0,0,1); vGroundDistance = aHeight-aBase;
    vec4 world=vec4(ndc,k*uDist,1.0);
    gl_Position = shadowPosition(world,uMVP*world);
})";
        const std::string fragment = std::string(R"(#version 300 es
precision highp float;
in vec3 vColour;
in vec3 vNormal;
in float vGroundDistance;
uniform vec4 uAlbedo;
uniform int uHasAlbedo;
out vec4 colour;
)" ) + daVinciShadowFragment + daVinciShader + R"(
void main() { if(uShadowPass!=0){colour=vec4(uShadowPass==2?vLinearDepth:vShadow.z);return;} colour = daVinciFog(uHasAlbedo!=0 ? vec4(uAlbedo.rgb * daVinciLight(vNormal,vGroundDistance),uAlbedo.a) : vec4(vColour,1.0)); })";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex.c_str()), fs = 0;
        try { fs = shader(GL_FRAGMENT_SHADER, fragment.c_str()); } catch (...) { glDeleteShader(vs); throw; }
        buildingProgram_ = glCreateProgram();
        glAttachShader(buildingProgram_, vs); glAttachShader(buildingProgram_, fs); glLinkProgram(buildingProgram_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(buildingProgram_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char, 4096> log{}; glGetProgramInfoLog(buildingProgram_, log.size(), nullptr, log.data());
            glDeleteProgram(buildingProgram_); buildingProgram_ = 0;
            throw std::runtime_error(std::string("Building program link: ") + log.data());
        }
        buildingTransform_ = glGetUniformLocation(buildingProgram_, "uTransform");
        buildingLift_ = glGetUniformLocation(buildingProgram_, "uLift");
        buildingMVP_ = glGetUniformLocation(buildingProgram_, "uMVP");
        buildingDist_ = glGetUniformLocation(buildingProgram_, "uDist");
        buildingAbsolute_ = glGetUniformLocation(buildingProgram_, "uAbsolute");
        buildingAlbedo_ = glGetUniformLocation(buildingProgram_, "uAlbedo");
        if (buildingTransform_ < 0 || buildingLift_ < 0 || buildingMVP_ < 0 || buildingDist_ < 0)
            throw std::runtime_error("Missing building uniform");
    }
    static void bindBuilding(GLuint name, bool terrain) {
        const auto stride = terrain ? 32U : kBuildingStride;
        glBindBuffer(GL_ARRAY_BUFFER, name);
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 2, GL_SHORT, GL_FALSE, stride, nullptr);
        glVertexAttribPointer(1, 1, terrain ? GL_FLOAT : GL_UNSIGNED_SHORT, GL_FALSE, stride, reinterpret_cast<void*>(terrain ? 12 : 4));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, reinterpret_cast<void*>(8));
        if (terrain) {
            glEnableVertexAttribArray(3); glEnableVertexAttribArray(4);
            glVertexAttribPointer(3,3,GL_BYTE,GL_TRUE,stride,reinterpret_cast<void*>(28));
            glVertexAttribPointer(4,1,GL_FLOAT,GL_FALSE,stride,reinterpret_cast<void*>(16));
        } else {
            glDisableVertexAttribArray(3); glDisableVertexAttribArray(4);
            glVertexAttrib3f(3,0,0,1); glVertexAttrib1f(4,0);
        }
    }
    void check(const char* operation) {
        auto error = diagnostics.getError();
        if (error != GL_NO_ERROR) throw std::runtime_error(std::string(operation) + ": " + std::to_string(error));
    }
    static GLuint shader(GLenum type, const char* source) {
        GLuint name = glCreateShader(type); glShaderSource(name, 1, &source, nullptr); glCompileShader(name);
        GLint compiled = 0; glGetShaderiv(name, GL_COMPILE_STATUS, &compiled);
        if (!compiled) {
            std::array<char, 4096> log{}; glGetShaderInfoLog(name, log.size(), nullptr, log.data());
            glDeleteShader(name); throw std::runtime_error(std::string("Tile shader: ") + log.data());
        }
        return name;
    }
    GLint location(const char* name) {
        GLint value = glGetUniformLocation(program_, name);
        if (value < 0) throw std::runtime_error(std::string("Missing tile uniform ") + name);
        return value;
    }
    void releaseLayer() {
        if (layerFbo_) glDeleteFramebuffers(1, &layerFbo_);
        if (layerTex_) glDeleteTextures(1, &layerTex_);
        if (layerDepth_) glDeleteRenderbuffers(1, &layerDepth_);
        layerFbo_ = layerTex_ = layerDepth_ = 0;
    }
    void ensureLayer(int width, int height) {
        if (compositeProgram_ == 0) {
            const char* vertex = R"(#version 300 es
layout(location=0) in vec2 aPosition;
out vec2 vUv;
void main() { vUv = aPosition; gl_Position = vec4(aPosition * 2.0 - 1.0, 0.0, 1.0); })";
            const char* fragment = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uLayer;
uniform float uAlpha;
out vec4 colour;
void main() { vec4 t = texture(uLayer, vUv); colour = vec4(t.rgb, t.a > 0.0 ? uAlpha : 0.0); })";
            GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
            compositeProgram_ = glCreateProgram();
            glAttachShader(compositeProgram_, vs); glAttachShader(compositeProgram_, fs); glLinkProgram(compositeProgram_);
            glDeleteShader(vs); glDeleteShader(fs);
            GLint linked = 0; glGetProgramiv(compositeProgram_, GL_LINK_STATUS, &linked);
            if (!linked) { glDeleteProgram(compositeProgram_); compositeProgram_ = 0; throw std::runtime_error("Fade program link failed"); }
            compositeLayer_ = glGetUniformLocation(compositeProgram_, "uLayer");
            compositeAlpha_ = glGetUniformLocation(compositeProgram_, "uAlpha");
            if (compositeLayer_ < 0 || compositeAlpha_ < 0) throw std::runtime_error("Missing fade uniform");
        }
        if (layerFbo_ != 0 && width == layerWidth_ && height == layerHeight_) return;
        releaseLayer();
        glGenTextures(1, &layerTex_); glBindTexture(GL_TEXTURE_2D, layerTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenRenderbuffers(1, &layerDepth_); glBindRenderbuffer(GL_RENDERBUFFER, layerDepth_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glGenFramebuffers(1, &layerFbo_); glBindFramebuffer(GL_FRAMEBUFFER, layerFbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, layerTex_, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, layerDepth_);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            releaseLayer(); throw std::runtime_error("Fade layer incomplete: " + std::to_string(status));
        }
        layerWidth_ = width; layerHeight_ = height;
        check("Create fade layer");
    }
    GLuint layerFbo_ = 0, layerTex_ = 0, layerDepth_ = 0, compositeProgram_ = 0;
    GLint compositeLayer_ = -1, compositeAlpha_ = -1;
    int layerWidth_ = 0, layerHeight_ = 0;
    bool stencilOn_ = true, maskOn_ = true; int coverShadow_ = -1;
    void setStencil(bool on) { if (on != stencilOn_) { if (on) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST); stencilOn_ = on; } }
    void setMask(bool on) { if (on != maskOn_) { const GLboolean v = on ? GL_TRUE : GL_FALSE; glColorMask(v, v, v, v); maskOn_ = on; } }
    void setCover(int mode) { if (mode != coverShadow_) { glUniform1i(coverMode_, mode); coverShadow_ = mode; } }
    static void bind(GLuint name) {
        glBindBuffer(GL_ARRAY_BUFFER, name);
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, kStride, nullptr);
        glVertexAttribPointer(1, 2, GL_BYTE, GL_TRUE, kStride, reinterpret_cast<void*>(8));
        glVertexAttribPointer(2, 1, GL_UNSIGNED_BYTE, GL_FALSE, kStride, reinterpret_cast<void*>(10));
    }
    GLuint program_ = 0, vao_ = 0;
    GLint transform_ = -1, radius_ = -1, clip_ = -1, colour_ = -1, stripe_ = -1, coverMode_ = -1;
    int width_ = 1, height_ = 1;
    RetainedGpuBuffer cover_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Item>> items_;
    std::uint64_t next_ = 0;
};
}  // namespace iosmaps
