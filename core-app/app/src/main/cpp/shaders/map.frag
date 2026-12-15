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
// Purpose: use the legacy flat crosswalk's exact 1:1 stripe coverage, without a generated bitmap.
// Invocation: mapped crosswalk draws only; contract: masks disable stripe, ordinary material colours are unchanged.
// Visual: source-aligned alternating white bars. Verification: shader compilation and tour screenshots on Actions.
void main() {
    if (pc.stripe.w != 0.0 && fract(stripePhase) >= 0.5) discard;
    // Purpose: apply family opacity after stripe rejection. Invocation: every map draw.
    // Contract: straight alpha with intrinsic material coverage. Verification: Vulkan road pixel check.
    outColor = vec4(pc.color.rgb,pc.color.a * pc.line.w);
}
