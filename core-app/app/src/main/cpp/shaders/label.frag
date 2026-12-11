#version 450
// Neutral masks retain platform shaping; colors/heights can change without another raster or tile upload.
layout(set=0,binding=0) uniform sampler2D atlas;
layout(location=0) in vec2 uv;
layout(location=0) out vec4 color;
layout(push_constant) uniform Push {vec4 rotation;vec4 fill;vec4 halo;} pc;
void main(){vec2 masks=texture(atlas,uv).rg;float f=masks.r*pc.fill.a;float h=masks.g*pc.halo.a*(1.0-f);color=vec4(pc.fill.rgb*f+pc.halo.rgb*h,f+h);}
