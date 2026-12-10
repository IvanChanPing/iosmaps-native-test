#version 450
// map.frag — flat colour from the push block (same block layout as map.vert).
layout(push_constant) uniform Push {
    vec4 transform;
    vec4 rotation;
    vec4 color;
    vec4 line;
} pc;
layout(location = 0) out vec4 outColor;
void main() { outColor = pc.color; }
