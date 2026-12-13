#version 450
// Purpose: fade the already-composited map once, preserving occlusion between land and roads.
// Invocation: full physical framebuffer, after intrinsic-opacity map drawing into the shared image.
// Contract: colour coverage A and weighted opacity g*A are rendered with identical blend states.
// Recover g per pixel, scale premultiplied colour AND alpha once, then ONE/ONE_MINUS_SRC_ALPHA.
// Visual: unchanged road colour stays constant throughout a tile fade. Verification: real Vulkan pixel regression.
layout(set=0,binding=0) uniform sampler2D groupImage;
layout(set=0,binding=1) uniform sampler2D groupOpacity;
layout(push_constant) uniform Composite { vec4 value; } pc;
layout(location=0) out vec4 outColor;
void main() {
    vec2 uv=gl_FragCoord.xy*pc.value.xy;
    vec4 color=texture(groupImage,uv);
    float weighted=texture(groupOpacity,uv).r;
    outColor=color*(color.a>0.0?clamp(weighted/color.a,0.0,1.0):0.0);
}
