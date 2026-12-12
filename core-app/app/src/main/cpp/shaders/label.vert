#version 450
// Display vertices are8 bytes: two-byte clip positions and two-byte atlas coordinates. Source paths stay immutable.
layout(location=0) in vec2 position;
layout(location=1) in vec2 texcoord;
layout(location=0) out vec2 uv;
layout(push_constant) uniform Push {vec4 rotation;vec4 fill;vec4 halo;vec4 sdf;vec4 retained;} pc;
// Retained hidden labels follow the ground camera; this affine correction is not a scale animation.
void main(){vec2 p=position*2.0*pc.retained.xy+pc.retained.zw;gl_Position=vec4(pc.rotation.x*p.x+pc.rotation.y*p.y,pc.rotation.z*p.x+pc.rotation.w*p.y,0,1);uv=texcoord;}
