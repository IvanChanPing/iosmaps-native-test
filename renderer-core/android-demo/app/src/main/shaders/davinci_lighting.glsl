// Purpose: canonical Vulkan DaVinci lighting, shared by building and detailed fragments.
// Invocation: include at global scope; call with the immutable per-draw AO radius.
// Contract: descriptor set0 matches VulkanDaVinciLighting; preserve the GLES equations and cube samples.
// Verification: building lighting/AO regression matrix; no GLES shader changes.
layout(set=0, binding=0) uniform samplerCube ambientCube;
layout(std140, set=0, binding=1) uniform Lighting {
    vec4 directionEnabled;
    vec4 direct;
    vec4 ambient;
    vec4 sunAO;
    vec4 flatLook;
} light;
vec3 daVinciLight(vec3 normal, float distanceFromGround, float aoRadius) {
    if (light.directionEnabled.w == 0.0) return vec3(1.0);
    vec3 n = dot(normal,normal) > 0.0 ? normalize(normal) : vec3(0.0,0.0,1.0);
    vec3 rotated = vec3(light.sunAO.x*n.x-light.sunAO.y*n.y,
                        light.sunAO.y*n.x+light.sunAO.x*n.y,n.z);
    vec3 direct = light.direct.rgb * clamp(dot(light.directionEnabled.xyz,n),0.0,1.0);
    vec3 indirect = light.ambient.rgb * texture(ambientCube,rotated).rgb;
    float height = aoRadius > 0.0 ? distanceFromGround/aoRadius : 1.0;
    float ao = mix(1.0,0.5+0.5*clamp(n.z+height,0.0,1.0),light.sunAO.w);
    return direct + ao*indirect;
}
