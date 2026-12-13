#version 450
// map.vert — iOS Maps Core flat map vertex stage (slice 1). One vertex format for everything: tile-unit position (0..1, y up)
// + unit normal (tile units; zero for fills). Lines are extruded here by halfWidthPx along the normal, in screen pixels.
layout(push_constant) uniform Push {
    vec4 transform;   // xy = scale, zw = offset: logical clip = pos * scale + offset (tile -> clip, y flipped)
    vec4 rotation;    // 2x2 pre-rotation for the surface transform: clip.x = r.x*x + r.y*y, clip.y = r.z*x + r.w*y
    vec4 color;       // fragment colour (also read by map.frag)
    vec4 line;        // xy = 2/logical width, 2/logical height; z = half line width in pixels; w = source-family opacity
    vec4 stripe;      // source affine crosswalk mapping, transformed to packed position coordinates
    vec4 view;        // cos/sin oblique pitch, solid-only height/depth scale
} pc;
layout(location = 0) in vec2 position;
layout(location = 1) in vec2 normal;
layout(location = 0) out float stripePhase;
void main() {
    // Purpose: retain the source stripe phase across zoom/fallback with no extra vertex attributes.
    // Invocation: style-58 crosswalk batch; contract: affine interpolation, zero enable for other batches.
    // Verification: shared MapFlatLayers/path.frag formula and Actions detail screenshots.
    stripePhase = dot(position, pc.stripe.xy) + pc.stripe.z;
    vec2 p = position * pc.transform.xy + pc.transform.zw;
    // Tile y is up, clip y is down: a tile-space normal points (n.x, -n.y) on screen. Build-once mesh (mesh.hpp): position
    // and normal arrive as 16-bit normalized integers; the position's per-tile scale is folded into pc.transform, and the
    // normal is the miter direction stored at half length (miter <= 2), hence * 2.
    p += vec2(normal.x, -normal.y) * 2.0 * pc.line.z * pc.line.xy;
    p.y *= pc.view.x;
    gl_Position = vec4(pc.rotation.x * p.x + pc.rotation.y * p.y, pc.rotation.z * p.x + pc.rotation.w * p.y, 0.0, 1.0);
}
