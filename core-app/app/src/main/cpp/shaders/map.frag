#version 450
// map.frag — flat colour from the push block (same block layout as map.vert).
layout(push_constant) uniform Push {
    vec4 transform;
    vec4 rotation;
    vec4 color;
    vec4 line;
    vec4 stripe;
    vec4 view;
} pc;
layout(location = 0) in float stripePhase;
layout(location = 0) out vec4 outColor;
// Purpose: carry family fade independently of intrinsic style alpha into the grouped opacity attachment.
// Invocation: grouped map pipeline; direct pass ignores location1. Contract: identical SRC_ALPHA blending
// yields g*coverage without independentBlend. Verification: actual map-shader Vulkan pixel regression.
layout(location = 1) out vec4 outOpacity;
// Purpose: use the legacy flat crosswalk's exact 1:1 stripe coverage, without a generated bitmap.
// Invocation: mapped crosswalk draws only; contract: masks disable stripe, ordinary material colours are unchanged.
// Visual: source-aligned alternating white bars. Verification: shader compilation and tour screenshots on Actions.
void main() {
    if (pc.stripe.w != 0.0 && fract(stripePhase) >= 0.5) discard;
    outColor = pc.color;
    outOpacity = vec4(pc.line.w,0.0,0.0,pc.color.a);
}
