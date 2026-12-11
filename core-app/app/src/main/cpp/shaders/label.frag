#version 450
// Purpose: colour RG8 coverage without expanding text storage; RGBA pages contain only Apple artwork.
// Invocation: fresh VkLabels pass. Contract: premultiplied output with ONE/ONE_MINUS_SRC_ALPHA blending;
// fill.a=-1 selects separate colour artwork. Text colour/height changes never alter its raster.
layout(set=0,binding=0) uniform sampler2D atlas;
layout(location=0) in vec2 uv;
layout(location=0) out vec4 color;
layout(push_constant) uniform Push {vec4 rotation;vec4 fill;vec4 halo;} pc;
void main() {
    vec4 coverage=texture(atlas,uv);
    if(pc.fill.a<0.0) { color=vec4(coverage.rgb*coverage.a,coverage.a); return; }
    float fill=coverage.r*pc.fill.a;
    float halo=coverage.g*pc.halo.a*(1.0-fill);
    color=vec4(pc.fill.rgb*fill+pc.halo.rgb*halo,fill+halo);
}
