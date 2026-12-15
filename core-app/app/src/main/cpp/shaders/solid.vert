#version 450
// Purpose: project retained12-byte Apple buildings with the same orthographic ground view as map.vert.
// Invocation: depth-tested solid pass; contract: XY/Z SNORM16, wall normal SNORM8, sourceRGB or native style fallback.
// Visual: stationary tiered roofs and shaded walls with no rise animation.
// Verification: Actions shaders/3D/tile-fade receipts.
layout(push_constant) uniform Push {
    vec4 transform; vec4 rotation; vec4 color; vec4 line; vec4 stripe; vec4 view;
} pc;
layout(location=0) in vec2 position;
layout(location=1) in float elevation;
layout(location=2) in vec2 normal;
layout(location=3) in vec4 rgb;
layout(location=0) out vec4 faceColor;
void main() {
    vec2 p=position*pc.transform.xy+pc.transform.zw;
    float height=elevation*pc.view.z;
    // View distance = +Yup*sin(pitch)-Z*cos(pitch); p.y is Ydown, so both terms are negative.
    // Keeping this sign distinct from screenY prevents roofs and walls collapsing onto one depth plane at45degrees.
    float depth=0.5+(-p.y/pc.line.y*pc.view.y-height*pc.view.x)*pc.view.w;
    p.y=p.y*pc.view.x-height*pc.line.y*pc.view.y;
    gl_Position=vec4(pc.rotation.x*p.x+pc.rotation.y*p.y,pc.rotation.z*p.x+pc.rotation.w*p.y,depth,1.0);
    float shade=dot(normal,normal)<0.001?1.08:0.62+0.22*abs(normal.y)-0.08*normal.x;
    // Purpose: fade projected roofs and walls with their source, even outside the ground clip.
    // Invocation: solid draw. Contract: depth and shading unchanged. Verification: Vulkan spill pixels.
    faceColor=vec4(clamp((rgb.a>0.5?rgb.rgb:pc.color.rgb)*shade,0.0,1.0),pc.color.a*pc.line.w);
}
