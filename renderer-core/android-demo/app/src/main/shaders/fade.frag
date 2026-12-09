#version 450
#extension GL_GOOGLE_include_directive : require
precision mediump float;
#include "fade_push.glsl"
// Purpose: preserve TileGpuRenderer's exact colour/painted-alpha fade rule.
// Invocation: sampled layer composite. Contract: nearest sampling, unchanged sampled RGB;
// opacity applies wherever sampled alpha>0. Verification: real GLES transparent/opaque layers.
layout(set=0,binding=0) uniform sampler2D layer;
layout(location=0) in vec2 uv;
layout(location=0) out vec4 colour;
void main() { vec4 t = texture(layer,uv); colour = vec4(t.rgb,t.a>0.0 ? push.alpha : 0.0); }
