// Purpose: reuse the existing actual Vulkan/GLES targets, readback and presentation transform.
// Invocation: verify_vulkan_building <real buildings.vmp4> <existing real-flat fixture directory> <output directory>.
// Contract: production building_mesh, both original byte layouts, original material colours from
// verify_davinci, and unchanged GLES drawBuildings are the oracle. Positive images compare every
// RGBA byte; differences need source coverage/depth and same-triangle shader evidence, with
// the documented CTS precision class only for active cube sampling. Omitted draws and swapped
// material-channel controls use the same predicate. Raw images remain for explained differences.
#define main verify_opaque_flat_entry
#include "verify_vulkan_flat.cpp"
#undef main
#include "vulkan_building.hpp"
#include "bldg142.hpp"

namespace {
struct BuildingScope {
    Target& target;
    VulkanBuildingPass pass;
    VulkanMemory::Buffer vertices[2], copies[2];
    explicit BuildingScope(Target& value) : target(value) {}
    // Purpose: settle the isolated test device before releasing all building resources.
    // Invocation: success or exception. Contract: this wait is host-test-only; production
    // callers use observed serials, not an idle wait. Verification: guarded shutdown below.
    ~BuildingScope() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device,target.pool,0);
        pass.discardRecording(); pass.shutdown(UINT64_MAX);
        for (auto& b : copies) target.pass->memory().destroy(b);
        for (auto& b : vertices) target.pass->memory().destroy(b);
    }
};
void keepImage(const std::string& path, const std::vector<uint8_t>& image) {
    std::ofstream out(path,std::ios::binary);
    if (!out) throw std::runtime_error("building_evidence_output");
    out << "P6\n" << size << ' ' << size << "\n255\n";
    for (size_t p = 0; p < image.size(); p += 4) out.write(reinterpret_cast<const char*>(image.data()+p),3);
    if (!out) throw std::runtime_error("building_evidence_write");
}

// Purpose: qualify cross-API differences using the actual contributing building triangles.
// Invocation: only differing pixels of the unchanged full-scene test, including omitted draws.
// Contract: homogeneous clipping, CTS floor/ceil subpixel coverage, shared-edge friends, and
// depth intervals precede colour matching. Unlit colours are the original constant vertex
// bytes; lit intervals evaluate the unchanged GLES fragment shader at that real face's input
// bounds. The evaluation triangle is only a shader instrument, never map-geometry evidence.
// No pixel IDs or mismatch-count budget are accepted. Unsupported evidence is a hard failure.
// Verification: original camera/mode matrix and deliberately omitted draws use this same
// predicate; raw and unexplained counts are reported separately, alongside retained images.
// Sources: Vulkan fundamentals "Floating-Point Computation"; VK-GL-CTS a6d9cad05
// calculateTriangleCoverage; dEQP GLES2 functional.rasterization @0d06eb4; GLES3 cube filtering
// @aml_hef_341512030 es3fTextureFilteringTests.cpp:634-660 and computeFixedPointThreshold.
struct BuildingReference {
    using Clip = std::array<double,5>; // homogeneous XYZW plus the clipped ground-distance varying
    using Point = std::array<double,3>;
    using EdgeKey = std::array<double,6>;
    struct Edge { bool positive = false, negative = false; };
    struct Triangle {
        Point p[3];
        double invW[3]{}, ground[3]{};
        std::array<float,3> normal{};
        EdgeKey edges[3];
        uint32_t first = 0, albedo = 0;
        std::array<uint8_t,4> colour{};
        double area = 0, minX = 0, maxX = 0, minY = 0, maxY = 0;
    };
    struct Hit { const Triangle* triangle; unsigned uncertain; double low, high, groundLow, groundHigh; };
    const std::vector<uint8_t>& bytes;
    GlesTarget& gles;
    bool terrain;
    DaVinciLighting light;
    float pitch, bearing, tx, ty, unit, lift;
    double grid;
    std::vector<Triangle> triangles;
    std::map<EdgeKey,Edge> edges;
    GLint sourceProgram = 0;
    GLuint probeProgram = 0, probeVertex = 0;

    static EdgeKey edgeKey(Point a, Point b) {
        if (b < a) std::swap(a,b);
        return {a[0],a[1],a[2],b[0],b[1],b[2]};
    }
    static double cross(Point a, Point b, double x, double y) {
        return (b[0]-a[0])*(y-a[1])-(b[1]-a[1])*(x-a[0]);
    }
    static double plane(const Clip& p, int n) { return p[3] + (n%2 ? -p[n/2] : p[n/2]); }
    // Purpose: apply the native homogeneous view volume before projection. Invocation: each
    // source triangle. Contract: canonical intersections preserve shared vertices; no geometry
    // is added outside the six planes. Verification: pitched and clamped real-scene cases.
    static std::vector<Clip> clipped(std::vector<Clip> polygon) {
        for (int n = 0; n < 6 && !polygon.empty(); ++n) {
            std::vector<Clip> next;
            for (size_t i = 0; i < polygon.size(); ++i) {
                Clip a = polygon[i], b = polygon[(i+1)%polygon.size()];
                bool inA = plane(a,n) >= 0, inB = plane(b,n) >= 0;
                if (inA) next.push_back(a);
                if (inA == inB) continue;
                // Canonical endpoint order keeps a shared clipped edge identical in both faces.
                if (b < a) std::swap(a,b);
                double f = plane(a,n)/(plane(a,n)-plane(b,n));
                Clip p{}; for (size_t k = 0; k < p.size(); ++k) p[k] = a[k]+f*(b[k]-a[k]);
                p[n/2] = n%2 ? p[3] : -p[3];
                next.push_back(p);
            }
            polygon = std::move(next);
        }
        return polygon;
    }
    // Purpose: prepare immutable source evidence for one camera/light configuration.
    // Invocation: once per compared case. Contract: original bytes and shader height equations;
    // mixed per-triangle colour/flags reject instead of assuming constant attributes.
    // Verification: real decoder attribute census and both packed-layout test matrices.
    BuildingReference(const std::vector<uint8_t>& source, const VulkanBuildingMesh& mesh,
            const std::vector<uint32_t>& palette, GlesTarget& target, const DaVinciLighting& lighting,
            float p, float b, float x, float y, float u, float l, uint32_t vkBits)
        : bytes(source), gles(target), terrain(mesh.terrain), light(lighting),
          pitch(p), bearing(b), tx(x), ty(y), unit(u), lift(l) {
        require(vkBits >= 4 && vkBits <= 16 && gles.subpixelBits >= 4 && gles.subpixelBits <= 16,
                "building_reference_raster_precision");
        grid = std::ldexp(1.0,-std::min(vkBits,static_cast<uint32_t>(gles.subpixelBits)));
        auto push = make_building_push(size,size,pitch,bearing,tx,ty,unit,lift,terrain);
        const size_t stride = terrain ? 32 : 12;
        for (size_t first = 0; first < bytes.size()/stride; first += 3) {
            const auto* base = bytes.data()+first*stride;
            for (int i = 1; i < 3; ++i)
                require(!std::memcmp(base+8,base+i*stride+8,4),"building_reference_nonconstant_colour");
            if (terrain) for (int i = 1; i < 3; ++i)
                require(!std::memcmp(base+28,base+i*stride+28,3),"building_reference_nonconstant_normal");
            if (terrain && light.groundRelative && base[11] > 127) continue;
            uint32_t albedo = 0;
            if (terrain && !palette.empty()) {
                uint64_t material; std::memcpy(&material,base+20,8);
                auto found = std::find(mesh.materials.begin(),mesh.materials.end(),material);
                size_t index = static_cast<size_t>(found-mesh.materials.begin());
                if (index < palette.size()) albedo = palette[index];
            }
            std::vector<Clip> polygon;
            for (int i = 0; i < 3; ++i) {
                const auto* v = base+i*stride;
                int16_t xy[2]; uint16_t relative; float absolute = 0, baseHeight = 0;
                std::memcpy(xy,v,4); std::memcpy(&relative,v+4,2);
                if (terrain) { std::memcpy(&absolute,v+12,4); std::memcpy(&baseHeight,v+16,4); }
                float k = terrain ? absolute*push.height[0] : std::min(float(relative)*push.height[0],.9f);
                if (terrain && light.groundRelative) k = float(relative)*push.height[2];
                float input[]{(float(xy[0])/16384.f)*push.transform[0]+push.transform[2],
                              (float(xy[1])/16384.f)*push.transform[1]+push.transform[3],
                              k*push.height[1],1};
                Clip clip{};
                for (int row = 0; row < 4; ++row) for (int j = 0; j < 4; ++j)
                    clip[row] += double(push.camera[j*4+row])*input[j];
                clip[4] = terrain && light.groundRelative ? float(relative)*push.height[3] :
                    (terrain ? absolute-baseHeight : float(relative));
                polygon.push_back(clip);
            }
            polygon = clipped(std::move(polygon));
            for (size_t fan = 1; fan+1 < polygon.size(); ++fan) {
                Clip clip[]{polygon[0],polygon[fan],polygon[fan+1]};
                Triangle t; t.first = static_cast<uint32_t>(first); t.albedo = albedo;
                t.colour = {base[8],base[9],base[10],255};
                if (terrain) for (int k = 0; k < 3; ++k)
                    t.normal[k] = std::max(static_cast<int8_t>(base[28+k])/127.f,-1.f);
                for (int i = 0; i < 3; ++i) {
                    require(clip[i][3] > 0,"building_reference_clip_w");
                    t.p[i] = {(clip[i][0]/clip[i][3]+1)*size/2,
                              (1-clip[i][1]/clip[i][3])*size/2,(clip[i][2]/clip[i][3]+1)*.5};
                    t.invW[i] = 1/clip[i][3]; t.ground[i] = clip[i][4];
                }
                t.area = cross(t.p[0],t.p[1],t.p[2][0],t.p[2][1]);
                if (t.area == 0) continue;
                if (t.area < 0) {
                    std::swap(t.p[1],t.p[2]); std::swap(t.invW[1],t.invW[2]);
                    std::swap(t.ground[1],t.ground[2]); t.area = -t.area;
                }
                t.minX = std::min({t.p[0][0],t.p[1][0],t.p[2][0]});
                t.maxX = std::max({t.p[0][0],t.p[1][0],t.p[2][0]});
                t.minY = std::min({t.p[0][1],t.p[1][1],t.p[2][1]});
                t.maxY = std::max({t.p[0][1],t.p[1][1],t.p[2][1]});
                for (int i = 0; i < 3; ++i) {
                    t.edges[i] = edgeKey(t.p[i],t.p[(i+1)%3]);
                    auto& edge = edges[t.edges[i]];
                    double side = cross({t.edges[i][0],t.edges[i][1],t.edges[i][2]},
                                        {t.edges[i][3],t.edges[i][4],t.edges[i][5]},
                                        t.p[(i+2)%3][0],t.p[(i+2)%3][1]);
                    edge.positive = edge.positive || side > 0; edge.negative = edge.negative || side < 0;
                }
                triangles.push_back(t);
            }
        }
    }
    // Purpose: release only the local shader-evaluation program. Invocation: case scope exit.
    // Contract: original renderer/fragment shader remain owned and alive in GlesTarget.
    // Verification: subsequent full-scene cases continue using the original renderer.
    ~BuildingReference() {
        if (probeProgram) {
            GLint current = 0; glGetIntegerv(GL_CURRENT_PROGRAM,&current);
            if (static_cast<GLuint>(current) == probeProgram) glUseProgram(0);
            glDeleteProgram(probeProgram);
        }
        if (probeVertex) glDeleteShader(probeVertex);
    }
    std::array<Point,4> rounded(Point p) const {
        double x0 = std::floor(p[0]/grid)*grid, x1 = std::ceil(p[0]/grid)*grid;
        double y0 = std::floor(p[1]/grid)*grid, y1 = std::ceil(p[1]/grid)*grid;
        return {Point{x0,y0,p[2]},Point{x1,y0,p[2]},Point{x1,y1,p[2]},Point{x0,y1,p[2]}};
    }
    // Purpose: classify source coverage and a possible depth interval. Invocation: mismatched
    // sample only. Contract: queried raster grid, CTS hit box, explicit fixed-function/D24
    // precision; not a colour threshold. Verification: missing-draw controls and depth probes.
    bool coverage(const Triangle& t, double x, double y, Hit& hit) const {
        // CTS single-sample hit box: three subpixels for accumulated raster arithmetic.
        const double radius = 3*grid;
        if (x < t.minX-radius-grid || x > t.maxX+radius+grid ||
            y < t.minY-radius-grid || y > t.maxY+radius+grid) return false;
        auto a = rounded(t.p[0]), b = rounded(t.p[1]), c = rounded(t.p[2]);
        const std::array<Point,4> vertices[]{a,b,c};
        const double infinity = std::numeric_limits<double>::infinity();
        hit = {&t,0,infinity,-infinity,infinity,-infinity};
        for (int edge = 0; edge < 3; ++edge) {
            double low = std::numeric_limits<double>::infinity(), high = -low;
            for (auto v : vertices[edge]) for (auto w : vertices[(edge+1)%3])
                for (double dx : {-radius,radius}) for (double dy : {-radius,radius}) {
                    double value = cross(v,w,x+dx,y+dy);
                    low = std::min(low,value); high = std::max(high,value);
                }
            if (high < 0) return false;
            if (low <= 0) hit.uncertain |= 1u << edge;
        }
        for (auto p0 : a) for (auto p1 : b) for (auto p2 : c) {
            double area = cross(p0,p1,p2[0],p2[1]);
            if (area <= 0) continue;
            for (double dx : {-radius,0.0,radius}) for (double dy : {-radius,0.0,radius}) {
                double weights[]{cross(p1,p2,x+dx,y+dy)/area,cross(p2,p0,x+dx,y+dy)/area,
                                 cross(p0,p1,x+dx,y+dy)/area};
                if (*std::min_element(weights,weights+3) < 0) continue;
                double z = weights[0]*p0[2]+weights[1]*p1[2]+weights[2]*p2[2];
                hit.low = std::min(hit.low,z); hit.high = std::max(hit.high,z);
                double denominator = 0, ground = 0;
                for (int i = 0; i < 3; ++i) {
                    denominator += weights[i]*t.invW[i];
                    ground += weights[i]*t.invW[i]*t.ground[i];
                }
                require(denominator > 0,"building_reference_interpolation_w");
                ground /= denominator;
                hit.groundLow = std::min(hit.groundLow,ground);
                hit.groundHigh = std::max(hit.groundHigh,ground);
            }
        }
        if (!std::isfinite(hit.low)) {
            hit.low = std::min({t.p[0][2],t.p[1][2],t.p[2][2]});
            hit.high = std::max({t.p[0][2],t.p[1][2],t.p[2][2]});
            hit.groundLow = std::min({t.ground[0],t.ground[1],t.ground[2]});
            hit.groundHigh = std::max({t.ground[0],t.ground[1],t.ground[2]});
        }
        // Vulkan specifies about one part in 100000 for individual fixed-function operations.
        // This checker applies that sentence to the interpolated result as its own acceptance
        // model, not as a proof of accumulated error. Add D24's adjacent conversion step;
        // values outside this per-triangle interval still fail.
        double error = std::max(std::abs(hit.low),std::abs(hit.high))*1e-5 + 1.0/16777215;
        hit.low -= error; hit.high += error;
        double varyingError = std::max(std::abs(hit.groundLow),std::abs(hit.groundHigh))*1e-5;
        hit.groundLow -= varyingError; hit.groundHigh += varyingError;
        return true;
    }
    // Purpose: bind and capture the original building shader using a real contributing face.
    // Invocation: once when the colour evaluator is initialized. Contract: same material/light/
    // camera, temporary geometry retired after native readback; original shader stays owned
    // by GlesTarget. Verification: captured program, uniforms, link and readback checks.
    void bindSourceShader(const Triangle& t) {
        const size_t stride = terrain ? 32 : 12;
        std::vector<uint8_t> face(bytes.begin()+t.first*stride,bytes.begin()+(t.first+3)*stride);
        uint64_t id = gles.renderer->addBuildings(face,terrain);
        struct Retire { TileGpuRenderer& renderer; uint64_t id; ~Retire() { renderer.remove(id); } } retire{*gles.renderer,id};
        const float clip[]{0,0,1,1};
        (void)gles.draw(pitch,bearing,tx,clip,0,[&](TileGpuRenderer& renderer,uint64_t) {
            // Transparent background identifies actual coverage; every building fragment is opaque.
            glClearColor(0,0,0,0); glClear(GL_COLOR_BUFFER_BIT);
            renderer.setDaVinciLighting(light);
            renderer.drawBuildings(id,tx,ty,unit,lift,terrain ? std::vector<uint32_t>{t.albedo} : std::vector<uint32_t>{});
            glGetIntegerv(GL_CURRENT_PROGRAM,&sourceProgram); // endBuildings restores the flat program
            renderer.endBuildings();
        });
    }
    // Purpose: reuse the actual linked GLES fragment shader when a real face is subpixel and
    // produces no nearby GLES sample. Invocation: lit contributor evidence only. Contract:
    // the instrument supplies that face's constant normal/colour and a derived ground-distance
    // bound; geometry qualification happened separately. No replacement lighting formula.
    // Verification: shader link/uniform/readback checks and original full-scene controls.
    std::array<uint8_t,4> evaluate(const Triangle& t, float distance) {
        if (!probeProgram) {
            bindSourceShader(t);
            require(sourceProgram != 0,"building_reference_program");
            probeProgram = glCreateProgram(); require(probeProgram != 0,"building_reference_program_create");
            GLuint attached[8]{}; GLsizei count = 0;
            glGetAttachedShaders(static_cast<GLuint>(sourceProgram),8,&count,attached);
            bool fragment = false;
            for (GLsizei i = 0; i < count; ++i) {
                GLint kind = 0; glGetShaderiv(attached[i],GL_SHADER_TYPE,&kind);
                if (kind == GL_FRAGMENT_SHADER) { glAttachShader(probeProgram,attached[i]); fragment = true; }
            }
            require(fragment,"building_reference_fragment_missing");
            const char* vertex = R"(#version 300 es
precision highp float;
uniform vec3 referenceNormal, referenceColour;
uniform float referenceDistance;
out vec3 vColour;
out highp vec3 vNormal;
out highp float vGroundDistance;
void main() {
    vec2 positions[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
    gl_Position = vec4(positions[gl_VertexID],0,1);
    vColour = referenceColour; vNormal = referenceNormal; vGroundDistance = referenceDistance;
})";
            probeVertex = glCreateShader(GL_VERTEX_SHADER);
            glShaderSource(probeVertex,1,&vertex,nullptr); glCompileShader(probeVertex);
            GLint valid = 0; glGetShaderiv(probeVertex,GL_COMPILE_STATUS,&valid);
            require(valid,"building_reference_vertex_compile");
            glAttachShader(probeProgram,probeVertex); glLinkProgram(probeProgram);
            glGetProgramiv(probeProgram,GL_LINK_STATUS,&valid);
            require(valid,"building_reference_fragment_link");
            glUseProgram(probeProgram);
            struct Uniform { const char* name; int components; bool integer; };
            const Uniform uniforms[]{{"uLightDirection",3,false},{"uLightColour",3,false},
                {"uAmbientColour",3,false},{"uSunRotation",2,false},{"uGroundAO",2,false},
                {"uLightingEnabled",1,true},{"uFlatLook",3,false},{"uAmbientCube",1,true}};
            for (const auto& uniform : uniforms) {
                GLint from = glGetUniformLocation(static_cast<GLuint>(sourceProgram),uniform.name);
                GLint to = glGetUniformLocation(probeProgram,uniform.name);
                require(from >= 0 && to >= 0,"building_reference_light_uniform");
                if (uniform.integer) { GLint value; glGetUniformiv(static_cast<GLuint>(sourceProgram),from,&value); glUniform1i(to,value); }
                else {
                    float value[4]{}; glGetUniformfv(static_cast<GLuint>(sourceProgram),from,value);
                    if (uniform.components == 2) glUniform2fv(to,1,value); else glUniform3fv(to,1,value);
                }
            }
        }
        glUseProgram(probeProgram);
        glUniform3fv(glGetUniformLocation(probeProgram,"referenceNormal"),1,t.normal.data());
        glUniform3f(glGetUniformLocation(probeProgram,"referenceColour"),t.colour[0]/255.f,t.colour[1]/255.f,t.colour[2]/255.f);
        glUniform1f(glGetUniformLocation(probeProgram,"referenceDistance"),distance);
        glUniform4f(glGetUniformLocation(probeProgram,"uAlbedo"),((t.albedo>>16)&255)/255.f,
                    ((t.albedo>>8)&255)/255.f,(t.albedo&255)/255.f,1);
        glViewport(0,0,1,1); glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        glBindVertexArray(0); glDrawArrays(GL_TRIANGLES,0,3);
        std::array<uint8_t,4> colour{};
        glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,colour.data());
        require(glGetError() == GL_NO_ERROR && colour[3] == 255,"building_reference_fragment_readback");
        return colour;
    }
    // Purpose: require a common source explanation for BOTH observed pixel values.
    // Invocation: each raw difference. Contract: definite foreground excludes clear background;
    // shared-edge friends must be this pair's opposite-side triangles, not unrelated neighbours.
    // Verification: identical acceptance for positive images and deliberate missing geometry.
    bool explains(const uint8_t* actual, const uint8_t* expected, uint32_t px, uint32_t py, bool trace = false) {
        if (actual[3] != 255 || expected[3] != 255) return false;
        const uint8_t background[]{249,245,237,255};
        std::vector<Hit> hits;
        double front = std::numeric_limits<double>::infinity();
        bool definite = false, external = false;
        for (const auto& t : triangles) {
            Hit hit{};
            if (!coverage(t,px+.5,py+.5,hit)) continue;
            hits.push_back(hit);
            if (!hit.uncertain) { definite = true; front = std::min(front,hit.high); }
            for (int e = 0; e < 3; ++e) if (hit.uncertain & (1u << e)) {
                const auto& edge = edges.at(t.edges[e]);
                external = external || !(edge.positive && edge.negative);
            }
        }
        // If only the common edge is uncertain and every other half-plane is definite,
        // opposite-side friends jointly cover the sample under the SAME vertex rounding.
        for (size_t i = 0; i < hits.size(); ++i) for (size_t j = i+1; j < hits.size(); ++j)
            for (int a = 0; a < 3; ++a) if (hits[i].uncertain == (1u << a))
                for (int b = 0; b < 3; ++b) if (hits[j].uncertain == (1u << b) &&
                        hits[i].triangle->edges[a] == hits[j].triangle->edges[b] &&
                        hits[i].triangle->p[a] == hits[j].triangle->p[(b+1)%3] &&
                        hits[i].triangle->p[(a+1)%3] == hits[j].triangle->p[b]) {
                    const auto& edge = edges.at(hits[i].triangle->edges[a]);
                    if (edge.positive && edge.negative) {
                        definite = true; front = std::min(front,std::max(hits[i].high,hits[j].high));
                    }
                }
        if (trace) std::cout << "BUILDING_REFERENCE_TRACE x=" << px << " y=" << py
            << " hits=" << hits.size() << " definite=" << definite << " external=" << external << " front=" << front
            << " actual=" << unsigned(actual[0]) << ',' << unsigned(actual[1]) << ',' << unsigned(actual[2])
            << " expected=" << unsigned(expected[0]) << ',' << unsigned(expected[1]) << ',' << unsigned(expected[2]) << '\n';
        if (hits.empty() || (!definite && !external)) return false;
        bool actualMatch = !definite && !std::memcmp(actual,background,4);
        bool expectedMatch = !definite && !std::memcmp(expected,background,4);
        auto match = [](const uint8_t* a, const uint8_t* b, int threshold) {
            if (a[3] != b[3]) return false;
            for (int k = 0; k < 3; ++k) if (std::abs(int(a[k])-int(b[k])) > threshold) return false;
            return true;
        };
        for (const auto& hit : hits) {
            if (hit.low > front) continue;
            const auto& t = *hit.triangle;
            if (trace) std::cout << "BUILDING_REFERENCE_FACE first=" << t.first << " uncertain=" << hit.uncertain
                << " low=" << hit.low << " high=" << hit.high << " albedo=" << t.albedo << '\n';
            if (!t.albedo) {
                actualMatch = actualMatch || match(actual,t.colour.data(),0);
                expectedMatch = expectedMatch || match(expected,t.colour.data(),0);
            } else {
                float lower = std::nextafter(static_cast<float>(hit.groundLow),-std::numeric_limits<float>::infinity());
                float upper = std::nextafter(static_cast<float>(hit.groundHigh),std::numeric_limits<float>::infinity());
                auto lowColour = evaluate(t,lower), highColour = evaluate(t,upper);
                if (trace) {
                    std::cout << "BUILDING_REFERENCE_SHADE ground=" << lower << ',' << upper
                        << " low=" << unsigned(lowColour[0]) << ',' << unsigned(lowColour[1]) << ',' << unsigned(lowColour[2])
                        << " high=" << unsigned(highColour[0]) << ',' << unsigned(highColour[1]) << ',' << unsigned(highColour[2]) << '\n';
                }
                // CTS's 6-bit linear-cube threshold is about 3.984 UNORM8 steps against an
                // ideal float reference. These are two quantized GPU outputs: four steps is
                // tighter than combining both implementations' error and rounding allowances.
                // Only active cube lighting receives it; alpha/unlit/flat-look remain exact.
                int threshold = light.enabled && !light.flatLook ? 4 : 0;
                // With a constant normal, the canonical AO equation is monotone in distance;
                // endpoint evaluations bound every perspective-interpolated value above.
                auto within = [&](const uint8_t* value) {
                    for (int k = 0; k < 3; ++k)
                        if (int(value[k]) < std::min(lowColour[k],highColour[k])-threshold ||
                            int(value[k]) > std::max(lowColour[k],highColour[k])+threshold) return false;
                    return true;
                };
                actualMatch = actualMatch || within(actual);
                expectedMatch = expectedMatch || within(expected);
            }
            if (actualMatch && expectedMatch) return true;
        }
        if (trace) std::cout << "BUILDING_REFERENCE_MATCH actual=" << actualMatch << " expected=" << expectedMatch << '\n';
        return actualMatch && expectedMatch;
    }
    // Purpose: apply one predicate to every positive pixel and the omitted-draw controls.
    // Invocation: full comparison, or first-hard existence query. Contract: full target shape;
    // stop changes the count's extent only. Verification: each omitted mesh must still reject.
    size_t hardDifferences(const std::vector<uint8_t>& actual, const std::vector<uint8_t>& expected, bool stop = false) {
        require(actual.size() == size*size*4 && expected.size() == actual.size(),"building_reference_image_shape");
        size_t hard = 0;
        for (size_t p = 0; p < actual.size(); p += 4)
            if (std::memcmp(actual.data()+p,expected.data()+p,4) &&
                    !explains(actual.data()+p,expected.data()+p,(p/4)%size,(p/4)/size)) {
                ++hard;
                // Bounded box-readable diagnostic: first unexplained positive sample per case.
                // It changes no acceptance decision and keeps negative controls quiet.
                if (!stop && hard == 1) explains(actual.data()+p,expected.data()+p,(p/4)%size,(p/4)/size,true);
                if (stop) break;
            }
        return hard;
    }
};
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    try {
        std::string fixtures = argv[2], output = argv[3];
        VulkanFlatGeometry flatGeometry{read(fixtures+"/fill.vertices"),{},false,false};
        auto tile = read(argv[1]);
        std::vector<uint8_t> bytes[2];
        building_mesh(tile,{},bytes[0],&bytes[1]);
        require(!bytes[0].empty() && !bytes[1].empty(),"real_building_fixture_empty");
        VulkanBuildingMesh meshes[]{VulkanBuildingMesh::describe(bytes[0],false),VulkanBuildingMesh::describe(bytes[1],true)};
        require(meshes[0].count == meshes[1].count,"building_layout_vertex_count");
        std::vector<uint32_t> palette;
        for (uint64_t id : meshes[1].materials) {
            // Actual fetched material colours already asserted by verify_davinci.cpp, not invented test albedos.
            if (id == 1225542048598196492ull) palette.push_back(0xfff7f7f1u);
            else if (id == 1225542048598202226ull) palette.push_back(0xfffff8e8u);
            else throw std::runtime_error("unmapped_real_building_material");
        }
        require(!palette.empty(),"no_real_material_palette");
        // Optional diagnostic uses the native GL clip-depth contract, without changing fixture/camera.
        const bool probeDepth = std::getenv("BUILDING_DEPTH_CLIP_CONTROL") != nullptr;
        VkPhysicalDeviceDepthClipControlFeaturesEXT depthFeature{};
        depthFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT;
        std::vector<const char*> extensions;
        Target target; target.initialize(flatGeometry,true,[&](VkPhysicalDevice physical,VkDeviceCreateInfo& info) {
            if (!probeDepth) return;
            uint32_t count = 0;
            check(vkEnumerateDeviceExtensionProperties(physical,nullptr,&count,nullptr),"depth_extension_count");
            std::vector<VkExtensionProperties> available(count);
            check(vkEnumerateDeviceExtensionProperties(physical,nullptr,&count,available.data()),"depth_extensions");
            bool supported = false;
            for (const auto& extension : available)
                if (!std::strcmp(extension.extensionName,VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) supported = true;
            if (supported) {
                VkPhysicalDeviceFeatures2 features{}; features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                features.pNext = &depthFeature; vkGetPhysicalDeviceFeatures2(physical,&features);
                supported = depthFeature.depthClipControl;
            }
            std::cout << "BUILDING_DEPTH_CLIP_CONTROL " << (supported ? "SUPPORTED" : "UNSUPPORTED") << std::endl;
            require(supported,"depth_clip_control_probe_unsupported");
            for (uint32_t i = 0; i < info.enabledExtensionCount; ++i) extensions.push_back(info.ppEnabledExtensionNames[i]);
            extensions.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
            info.enabledExtensionCount = static_cast<uint32_t>(extensions.size()); info.ppEnabledExtensionNames = extensions.data();
            depthFeature.pNext = const_cast<void*>(info.pNext); info.pNext = &depthFeature;
        });
        GlesTarget gles(flatGeometry);
        BuildingScope scope(target);
        auto& pass = scope.pass; auto& memory = target.pass->memory();
        check(pass.initialize(target.physical,target.device,memory,probeDepth),"building_initialize");
        require(pass.target(target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_S8_UINT,0)==VK_ERROR_FORMAT_NOT_SUPPORTED,
                "building_accepted_stencil_without_depth");
        check(pass.target(target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,0),"building_target");
        uint64_t glIds[2]{};
        VulkanBuildingBinding bindings[2];
        for (int i = 0; i < 2; ++i) {
            check(memory.upload(bytes[i],VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,scope.vertices[i]),"building_vertex_upload");
            check(memory.readback(scope.vertices[i].size,scope.copies[i]),"building_vertex_readback");
            bindings[i] = {scope.vertices[i].buffer,scope.vertices[i].offset,bytes[i].size(),true};
            glIds[i] = gles.renderer->addBuildings(bytes[i],i!=0);
            require(gles.renderer->buildingMaterials(glIds[i])==meshes[i].materials,"building_material_order_changed");
        }
        bool badRejected = false;
        auto malformed = bytes[0]; malformed.pop_back();
        try { VulkanBuildingMesh::describe(malformed,false); } catch (const std::invalid_argument&) { badRejected = true; }
        require(badRejected,"building_bad_stride_accepted");
        DaVinciLighting light;
        require(pass.prepareFrame(2,0,light)==VK_ERROR_INITIALIZATION_FAILED,"building_bad_slot_accepted");
        size_t cases = 0, failures = 0, negatives = 0, fenceGuards = 0, nonblank = 0;
        size_t rawCases = 0, rawPixels = 0, hardPixels = 0;
        size_t colourControls = 0, colourNegatives = 0;
        bool copied = false;
        const float clip[]{0,0,1,1};
        // The reused target width is unsigned: convert before negation to keep the camera over the real tile.
        const float tx = -static_cast<float>(size)/2.f, ty = size+size/2.f, unit = 2.f*size;
        require(tx < 0 && tx > -static_cast<float>(size),"building_test_camera_placement");
        auto flat = make_flat_push(size,size,0,0,0,size,size,clip,0,0xff276fc0);
        // Exercise the real failed-recording owner path before any cube upload is submitted.
        check(pass.prepareFrame(0,0,light),"building_prepare_abandoned");
        struct AbandonedRecording {};
        bool abandoned = false;
        try {
            target.draw(flat,{},[&](VkCommandBuffer command) {
                pass.encodeUploads(command); throw AbandonedRecording{};
            });
        } catch (const AbandonedRecording&) { abandoned = true; pass.discardRecording(); }
        require(abandoned && target.submittedSerial==0,"building_abandoned_submission");
        // Two real tiles share a frame UBO but have different AO radii. Their signed16 XY
        // bounds and bearing0 keep them on separate viewport halves; verify that coverage too.
        auto aoPair = [&](float leftRadius, float rightRadius, bool reverse, int selection, float fallback) {
            DaVinciLighting tileLight; tileLight.flatLook = false; tileLight.aoRadius = fallback;
            uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
            check(pass.prepareFrame(slot,target.completedSerial,tileLight),"building_pair_prepare");
            VulkanBuildingPush pushes[]{
                make_building_push(size,size,.65f,0,64,320,64,.001f,true),
                make_building_push(size,size,.65f,0,384,320,64,.001f,true)};
            pushes[0].aoRadius = leftRadius; pushes[1].aoRadius = rightRadius;
            auto image = target.draw(flat,[&](VkCommandBuffer command) {
                for (int n = 0; n < 2; ++n) {
                    int i = reverse ? 1-n : n;
                    if (selection & (1 << i)) pass.draw(command,slot,size,size,bindings[1],meshes[1],pushes[i],palette);
                }
            },[&](VkCommandBuffer command) { pass.encodeUploads(command); },
              [&](uint64_t serial) { pass.submitted(slot,serial); });
            pass.collect(target.completedSerial); return image;
        };
        auto aoA = aoPair(0,0,false,3,0), aoB = aoPair(.5f,.5f,false,3,0);
        auto aoMixed = aoPair(0,.5f,false,3,0);
        require(aoPair(0,.5f,true,3,0)==aoMixed,"building_per_draw_ao_order");
        require(aoPair(-1,-1,false,3,0)==aoA && aoPair(-1,-1,false,3,.5f)==aoB,"building_ao_fallback_changed");
        auto leftOnly = aoPair(0,0,false,1,0), rightOnly = aoPair(0,0,false,2,0);
        size_t changedLeft = 0, changedRight = 0;
        const uint8_t background[]{249,245,237,255};
        for (size_t p = 0; p < aoMixed.size(); p += 4) {
            bool left = (p/4)%size < size/2;
            require(!std::memcmp((left ? rightOnly : leftOnly).data()+p,background,4),"building_ao_test_tiles_overlap");
            require(!std::memcmp(aoMixed.data()+p,(left ? aoA : aoB).data()+p,4),"building_per_draw_ao_overwritten");
            if (std::memcmp(aoA.data()+p,aoB.data()+p,4)) { if (left) ++changedLeft; else ++changedRight; }
        }
        require(changedLeft && changedRight,"building_ao_controls_no_visible_effect");
        std::cout << "BUILDING_PER_DRAW_AO_PASS left_changed=" << changedLeft << " right_changed=" << changedRight
                  << " mixed_exact reverse_exact inherited_exact" << std::endl;
        // Preserve the original144 cases and their evidence IDs; append24 clamp-branch cases.
        struct Case { int terrain,mode; std::array<float,2> angle; unsigned orientation; float lift; };
        std::vector<Case> matrix;
        for (int terrain = 0; terrain < 2; ++terrain)
        for (int mode = 0; mode < (terrain ? 5 : 1); ++mode)
        for (auto angle : {std::array<float,2>{0,0},std::array<float,2>{.65f,.45f},std::array<float,2>{.9f,-1.2f}})
        for (unsigned orientation = 0; orientation < 8; ++orientation)
            matrix.push_back({terrain,mode,angle,orientation,.001f});
        bool reachesClamp = false;
        for (size_t i = 0; i < bytes[0].size(); i += 12) {
            uint16_t height; std::memcpy(&height,bytes[0].data()+i+4,2);
            reachesClamp = reachesClamp || float(height)*.1f >= .9f;
        }
        require(reachesClamp,"real_fixture_does_not_exercise_height_clamp");
        for (auto angle : {std::array<float,2>{0,0},std::array<float,2>{.65f,.45f},std::array<float,2>{.9f,-1.2f}})
        for (unsigned orientation = 0; orientation < 8; ++orientation)
            matrix.push_back({0,0,angle,orientation,1.f});
        for (const auto& test : matrix) {
            int terrain = test.terrain, mode = test.mode;
            auto angle = test.angle; unsigned orientation = test.orientation; float lift = test.lift;
            light = {};
            if (mode == 2) { light.flatLook = false; light.aoRadius = .01f; }
            if (mode == 3) { light.enabled = false; light.groundRelative = false; }
            if (mode == 4) { light.flatLook = false; light.groundRelative = false; light.aoEnabled = false; }
            const auto& colours = mode == 0 ? std::vector<uint32_t>{} : palette;
            auto swappedColours = colours;
            for (auto& colour : swappedColours)
                colour = (colour & 0xff00ff00u) | ((colour & 255u) << 16) | ((colour >> 16) & 255u);
            auto push = make_building_push(size,size,angle[0],angle[1],tx,ty,unit,lift,terrain!=0,
                static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation));
            auto render = [&](bool draw, bool swapColours = false) {
                uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
                check(pass.prepareFrame(slot,target.completedSerial,light),"building_prepare_frame");
                auto before = [&](VkCommandBuffer command) {
                    pass.encodeUploads(command);
                    if (!copied) for (int i = 0; i < 2; ++i) {
                        VkBufferCopy copy{0,0,scope.vertices[i].size};
                        target.api.vkCmdCopyBuffer(command,scope.vertices[i].buffer,scope.copies[i].buffer,1,&copy);
                    }
                };
                auto record = [&](VkCommandBuffer command) {
                    if (draw) pass.draw(command,slot,size,size,bindings[terrain],meshes[terrain],push,
                                        swapColours ? swappedColours : colours);
                };
                auto submitted = [&](uint64_t serial) {
                    pass.submitted(slot,serial);
                    // The device may already be finished, but the owner has not observed that serial yet.
                    require(pass.prepareFrame(slot,serial-1,light)==VK_NOT_READY,"building_reused_unobserved_uniform");
                    require(!pass.releaseTarget(serial-1) && !pass.shutdown(serial-1),"building_freed_unobserved_reader");
                    ++fenceGuards;
                };
                auto raw = target.draw(flat,record,before,submitted);
                if (!copied) {
                    for (int i = 0; i < 2; ++i) { check(memory.invalidate(scope.copies[i]),"building_invalidate"); target.bytes(bytes[i],scope.copies[i]); }
                    copied = true;
                }
                pass.collect(target.completedSerial);
                return presentedImage(raw,orientation);
            };
            auto actual = render(true);
            auto expected = gles.draw(angle[0],angle[1],tx,clip,0,[&](TileGpuRenderer& renderer,uint64_t) {
                renderer.setDaVinciLighting(light); renderer.drawBuildings(glIds[terrain],tx,ty,unit,lift,colours); renderer.endBuildings();
            });
            BuildingReference reference(bytes[terrain],meshes[terrain],colours,gles,light,
                angle[0],angle[1],tx,ty,unit,lift,target.subpixelBits);
            size_t hard = reference.hardDifferences(actual,expected);
            size_t different = 0, visible = 0;
            for (size_t p = 0; p < actual.size(); p += 4) {
                if (std::memcmp(actual.data()+p,expected.data()+p,4)) ++different;
                if (expected[p]!=249 || expected[p+1]!=245 || expected[p+2]!=237) ++visible;
            }
            if (visible) ++nonblank;
            if (different || !visible) {
                if (different) ++rawCases;
                if (hard) ++failures;
                rawPixels += different; hardPixels += hard;
                std::cout << "BUILDING_DIFFERENCE case=" << cases << " terrain=" << terrain << " mode=" << mode
                          << " pitch=" << angle[0] << " bearing=" << angle[1] << " orientation=" << orientation
                          << " lift=" << lift << " pixels=" << different << " hard=" << hard << " visible=" << visible << std::endl;
                keepImage(output+"/case-"+std::to_string(cases)+"-vulkan.ppm",actual);
                keepImage(output+"/case-"+std::to_string(cases)+"-gles.ppm",expected);
            }
            require(render(true)==actual,"building_repeat_changed");
            if (visible && reference.hardDifferences(render(false),expected,true) > 0) ++negatives;
            // Actual GPU negative: reproduce an ARGB/BGRA packing mistake using the same real
            // material bytes. Flat-look and disabled-light cases have no cube-precision allowance.
            if (terrain && (mode == 1 || mode == 3)) {
                ++colourControls;
                if (reference.hardDifferences(render(true,true),expected,true) > 0) ++colourNegatives;
            }
            ++cases;
        }
        std::cout << "BUILDING_COUNTS cases=" << cases << " nonblank=" << nonblank << " negatives=" << negatives
                  << " mismatched=" << rawCases << " hard_cases=" << failures
                  << " raw_pixels=" << rawPixels << " hard_pixels=" << hardPixels
                  << " colour_controls=" << colourControls << " colour_negatives=" << colourNegatives
                  << " discarded_recording=" << abandoned << " clamp_cases=24" << std::endl;
        require(nonblank==cases && negatives==cases,"building_blank_or_omitted_draw_control");
        require(colourControls > 0 && colourNegatives == colourControls,"building_wrong_material_channels_accepted");
        require(pass.releaseTarget(target.completedSerial),"building_release_target");
        check(pass.target(target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,target.completedSerial),"building_recreate_target");
        std::cout << "BUILDING_TARGET_RECREATE_PASS" << std::endl;
        require(!failures,"building_pixel_comparison_failed");
        std::cout << "VULKAN_BUILDING_PASS cases=" << cases << " negative_controls=" << negatives << " fence_guards=" << fenceGuards
                  << " colour_negatives=" << colourNegatives
                  << " legacy_vertices=" << meshes[0].count << " terrain_vertices=" << meshes[1].count
                  << " materials=" << palette.size() << " raw_pixels=" << rawPixels
                  << " orientations=8 source_coverage_depth_shader bytes guards repeat lighting cube material_runs target_recreate\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
