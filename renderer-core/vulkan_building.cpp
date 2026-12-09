#include "vulkan_building.hpp"
#include <algorithm>

namespace iosmaps {
namespace {
const uint32_t vertexShader[] =
#include "building.vert.inc"
;
const uint32_t fragmentShader[] =
#include "building.frag.inc"
;
}

VulkanBuildingMesh VulkanBuildingMesh::describe(const std::vector<uint8_t>& bytes, bool absolute) {
    const size_t stride = absolute ? 32 : 12;
    if (bytes.size() % (stride * 3) || bytes.size() / stride > static_cast<size_t>(INT32_MAX))
        throw std::invalid_argument("building_vertex_shape");
    VulkanBuildingMesh out; out.terrain = absolute; out.count = static_cast<uint32_t>(bytes.size() / stride);
    if (absolute) for (size_t p = 0; p < bytes.size(); p += stride) {
        float heights[2]; std::memcpy(heights, bytes.data() + p + 12, 8);
        if (!std::isfinite(heights[0]) || !std::isfinite(heights[1])) throw std::invalid_argument("building_height");
        uint64_t material; std::memcpy(&material, bytes.data() + p + 20, 8);
        auto found = std::find(out.materials.begin(), out.materials.end(), material);
        uint32_t index = static_cast<uint32_t>(found - out.materials.begin());
        if (found == out.materials.end()) out.materials.push_back(material);
        if (out.runs.empty() || out.runs.back().material != index)
            out.runs.push_back({static_cast<uint32_t>(p / stride), 0, index});
        ++out.runs.back().count;
    }
    for (const auto& run : out.runs) if (run.count % 3) throw std::invalid_argument("building_material_triangle");
    return out;
}

VulkanBuildingPush make_building_push(int width, int height, float pitch, float bearing,
        float tx, float ty, float unit, float lift, bool terrain, VkSurfaceTransformFlagBitsKHR transform) {
    if (!std::isfinite(lift) || lift < 0) throw std::invalid_argument("building_lift");
    const float clip[]{0,0,1,1};
    auto flat = orient_flat_push(make_flat_push(width,height,pitch,bearing,tx,ty,unit,clip,0,0xffffffff), transform);
    auto camera = build_map_camera(width,height,pitch,bearing);
    VulkanBuildingPush out{};
    std::memcpy(out.camera, flat.camera, sizeof(out.camera));
    std::memcpy(out.transform, flat.transform, sizeof(out.transform));
    out.height[0] = terrain ? unit / camera.distance : lift / 10.f;
    out.height[1] = camera.distance; out.height[2] = lift / 10.f;
    out.height[3] = (lift / 10.f) / (unit / camera.distance);
    out.style[0] = terrain ? 1 : 0;
    return out;
}

// Purpose: initialize building pipelines around the shared VulkanDaVinciLighting resource owner.
// Invocation: once per logical device, before target(). Contract: capability rejection precedes
// resources; partial failure destroys only unsubmitted objects. VMA owns all buffers/images.
// Verification: real host initialization, cube upload and frame-slot reuse/error guards.
VkResult VulkanBuildingPass::initialize(VkPhysicalDevice value, VkDevice logical, VulkanMemory& memory, bool clipControl) {
    if (device || !value || !logical || !memory.handle()) return VK_ERROR_INITIALIZATION_FAILED;
    for (VkFormat format : {VK_FORMAT_R16G16_SINT, VK_FORMAT_R16_UINT, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R32_SFLOAT, VK_FORMAT_R8G8B8A8_SNORM}) {
        VkFormatProperties properties{}; vkGetPhysicalDeviceFormatProperties(value, format, &properties);
        if (!(properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkPhysicalDeviceProperties limits{}; vkGetPhysicalDeviceProperties(value, &limits);
    if (limits.limits.maxPushConstantsSize < sizeof(VulkanBuildingPush)) return VK_ERROR_FEATURE_NOT_PRESENT;
    physical = value; device = logical; volkLoadDeviceTable(&api, device);
    depthClipControlEnabled = clipControl;
    VkResult result = lighting.initialize(value, logical, memory);
    const VkDescriptorSetLayout descriptors = lighting.descriptorLayout();
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(VulkanBuildingPush)};
    VkPipelineLayoutCreateInfo pipelineLayout{}; pipelineLayout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayout.setLayoutCount = 1; pipelineLayout.pSetLayouts = &descriptors;
    pipelineLayout.pushConstantRangeCount = 1; pipelineLayout.pPushConstantRanges = &range;
    if (result == VK_SUCCESS) result = api.vkCreatePipelineLayout(device,&pipelineLayout,nullptr,&layout);
    if (result != VK_SUCCESS) shutdown(UINT64_MAX);
    return result;
}

// Purpose: construct render-pass-compatible pipelines for the original two vertex formats.
// Invocation: target after prior readers retired. Contract: no tile scissor, no cull; LESS depth
// write and stencil0x80 replace preserve neighbouring-building and navigation occlusion semantics.
// Verification: source ABI checks and actual legacy/terrain/material/lighting comparisons.
VkResult VulkanBuildingPass::pipeline(VkRenderPass pass, VkSampleCountFlagBits samples, bool terrain,
        const VkShaderModule* modules, VkPipeline& output) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (int i = 0; i < 2; ++i) {
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stages[i].pName = "main";
        stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; stages[i].module = modules[i];
    }
    VkVertexInputBindingDescription binding{0,terrain ? 32u : 12u,VK_VERTEX_INPUT_RATE_VERTEX};
    // Legacy shaders ignore absolute/base/normal inputs; valid in-stride dummy attributes avoid
    // missing-input undefined values while retaining the exact12byte source vertex layout.
    VkVertexInputAttributeDescription attributes[]{
        {0,0,VK_FORMAT_R16G16_SINT,0},{1,0,VK_FORMAT_R16_UINT,4},{2,0,VK_FORMAT_R8G8B8A8_UNORM,8},
        {3,0,VK_FORMAT_R32_SFLOAT,terrain ? 12u : 0u},{4,0,VK_FORMAT_R32_SFLOAT,terrain ? 16u : 0u},
        {5,0,VK_FORMAT_R8G8B8A8_SNORM,terrain ? 28u : 8u}};
    VkPipelineVertexInputStateCreateInfo input{}; input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    input.vertexBindingDescriptionCount = 1; input.pVertexBindingDescriptions = &binding;
    input.vertexAttributeDescriptionCount = 6; input.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{}; assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{}; viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = viewport.scissorCount = 1;
    // Preserve GL clip depth only when the caller enabled the queried device feature.
    VkPipelineViewportDepthClipControlCreateInfoEXT clipControl{};
    clipControl.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT;
    clipControl.negativeOneToOne = VK_TRUE;
    if (depthClipControlEnabled) viewport.pNext = &clipControl;
    VkPipelineRasterizationStateCreateInfo raster{}; raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL; raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo msaa{}; msaa.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    msaa.rasterizationSamples = samples;
    VkPipelineDepthStencilStateCreateInfo depth{}; depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth.depthTestEnable = depth.depthWriteEnable = depth.stencilTestEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_LESS;
    depth.front.failOp = depth.front.depthFailOp = VK_STENCIL_OP_KEEP; depth.front.passOp = VK_STENCIL_OP_REPLACE;
    depth.front.compareOp = VK_COMPARE_OP_ALWAYS; depth.front.compareMask = depth.front.writeMask = depth.front.reference = 0x80;
    depth.back = depth.front;
    VkPipelineColorBlendAttachmentState attachment{}; attachment.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo blend{}; blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1; blend.pAttachments = &attachment;
    VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{}; dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 2; dynamic.pDynamicStates = states;
    VkGraphicsPipelineCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.stageCount = 2; info.pStages = stages; info.pVertexInputState = &input; info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport; info.pRasterizationState = &raster; info.pMultisampleState = &msaa;
    info.pDepthStencilState = &depth; info.pColorBlendState = &blend; info.pDynamicState = &dynamic;
    info.layout = layout; info.renderPass = pass;
    return api.vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&info,nullptr,&output);
}

// Purpose: replace only pipelines for a compatible depth-backed render pass.
// Invocation: initial target or swapchain/layer recreation after reader retirement. Contract:
// S8-only rejects, unsupported samples reject, and an unobserved reader returns NOT_READY without
// destroying old pipelines. Verification: target rejection, fence guard and recreation host cases.
VkResult VulkanBuildingPass::target(VkRenderPass pass, VkSampleCountFlagBits samples, VkFormat depthStencil, uint64_t completed) {
    if (!device || !pass) return VK_ERROR_INITIALIZATION_FAILED;
    if (depthStencil != VK_FORMAT_D24_UNORM_S8_UINT && depthStencil != VK_FORMAT_D32_SFLOAT_S8_UINT)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkImageFormatProperties supported{};
    VkResult result = vkGetPhysicalDeviceImageFormatProperties(physical,depthStencil,VK_IMAGE_TYPE_2D,VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,0,&supported);
    if (result != VK_SUCCESS) return result;
    if (!(supported.sampleCounts & samples)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (!releaseTarget(completed)) return VK_NOT_READY;
    VkShaderModule modules[2]{};
    VkShaderModuleCreateInfo module{}; module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    module.codeSize = sizeof(vertexShader); module.pCode = vertexShader;
    result = api.vkCreateShaderModule(device,&module,nullptr,&modules[0]);
    if (result == VK_SUCCESS) { module.codeSize = sizeof(fragmentShader); module.pCode = fragmentShader;
        result = api.vkCreateShaderModule(device,&module,nullptr,&modules[1]); }
    if (result == VK_SUCCESS) result = pipeline(pass,samples,false,modules,pipelines[0]);
    if (result == VK_SUCCESS) result = pipeline(pass,samples,true,modules,pipelines[1]);
    for (auto shader : modules) if (shader) api.vkDestroyShaderModule(device,shader,nullptr);
    if (result != VK_SUCCESS) releaseTarget(completed);
    return result;
}

// Purpose: publish one frame's immutable lighting only after its old readers are observed done.
// Invocation: before recording the frame slot. Contract: persistent UBO offset0, exact80bytes,
// VMA noncoherent flush; no descriptor mutation or driver wait. VK_NOT_READY preserves old bytes.
// Verification: slot reuse rejected before its serial; changed lighting pixels and stable repeats.
VkResult VulkanBuildingPass::prepareFrame(uint32_t slot, uint64_t completed, const DaVinciLighting& light) {
    return lighting.prepareFrame(slot, completed, light);
}

// Purpose: stage the actual six sky20Grey faces once, in the first consuming graphics submission.
// Invocation: before beginning a render pass. Contract: transfer-write -> fragment-read dependency;
// caller discards unsubmitted recordings explicitly and reports actual submit/completion serials.
// Verification: cube-lit material parity; staging cannot retire before its consuming fence.
void VulkanBuildingPass::encodeUploads(VkCommandBuffer command) {
    lighting.encodeUploads(command);
}

// Purpose: draw a published building mesh in the original contiguous material-run order.
// Invocation: inside the compatible render pass, after prepareFrame/encodeUploads. Contract:
// no upload or allocation here; borrowed geometry remains caller-owned and fence-retained.
// Missing palette entries use vertex colour; legacy ignores palettes. Verification: exact
// GLES pixels for both byte layouts, every lighting branch and eight surface orientations.
void VulkanBuildingPass::draw(VkCommandBuffer command, uint32_t slot, uint32_t width, uint32_t height,
        const VulkanBuildingBinding& binding, const VulkanBuildingMesh& mesh, VulkanBuildingPush push,
        const std::vector<uint32_t>& palette) {
    if (!device || !lighting.ready(slot) || !pipelines[mesh.terrain ? 1 : 0] ||
            !binding.published || !binding.vertices || !width || !height ||
            binding.offset % 4 || binding.bytes < static_cast<VkDeviceSize>(mesh.count) * (mesh.terrain ? 32 : 12))
        throw std::logic_error("building_draw_not_ready");
    if (!mesh.count) return;
    // Record the tile-specific radius with this draw; never overwrite a shared UBO between draws.
    if (push.aoRadius == -1) push.aoRadius = lighting.aoRadius(slot);
    else if (!std::isfinite(push.aoRadius) || push.aoRadius < 0) throw std::invalid_argument("building_draw_ao_radius");
    VkViewport viewport{0,0,static_cast<float>(width),static_cast<float>(height),0,1};
    VkRect2D scissor{{0,0},{width,height}};
    api.vkCmdSetViewport(command,0,1,&viewport); api.vkCmdSetScissor(command,0,1,&scissor);
    api.vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipelines[mesh.terrain ? 1 : 0]);
    const VkDescriptorSet descriptor = lighting.descriptor(slot);
    api.vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,1,&descriptor,0,nullptr);
    api.vkCmdBindVertexBuffers(command,0,1,&binding.vertices,&binding.offset);
    push.style[0] = mesh.terrain ? 1 : 0; push.style[1] = mesh.terrain && lighting.groundRelative(slot) ? 1 : 0;
    push.style[3] = depthClipControlEnabled ? 1 : 0;
    auto run = [&](uint32_t first, uint32_t count, uint32_t colour) {
        if (first > mesh.count || count > mesh.count-first) throw std::invalid_argument("building_material_range");
        push.style[2] = colour;
        api.vkCmdPushConstants(command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(push),&push);
        api.vkCmdDraw(command,count,1,first,0);
    };
    if (mesh.terrain && !palette.empty()) {
        for (const auto& batch : mesh.runs) run(batch.first,batch.count,batch.material < palette.size() ? palette[batch.material] : 0);
    } else run(0,mesh.count,0);
}
// Purpose: bind uniform/cube lifetimes to actual queue success. Invocation: successful submit
// callback only. Contract: monotonic nonzero serial and prepared slot; geometry tracking is the
// caller's responsibility. Verification: uniform reuse and destruction guards before observation.
void VulkanBuildingPass::submitted(uint32_t slot, uint64_t serial) {
    lighting.submitted(slot, serial);
    lastUse = serial;
}
// Purpose: release only the cube's upload staging after its reader finished. Invocation: observed
// fence update. Contract: image/descriptors persist, no waits; Verification: real pixel repeats.
void VulkanBuildingPass::collect(uint64_t completed) {
    lighting.collect(completed);
}
// Purpose: retire target pipelines without discarding device-wide cube/lighting resources.
// Invocation: target recreation or shutdown. Contract: false preserves every pipeline when the
// last reader is unobserved; only actual device loss bypasses this. Verification: host fence guards.
bool VulkanBuildingPass::releaseTarget(uint64_t completed, bool deviceLost) {
    if (!deviceLost && completed < lastUse) return false;
    for (auto& p : pipelines) { if (p) api.vkDestroyPipeline(device,p,nullptr); p = VK_NULL_HANDLE; }
    return true;
}
// Purpose: destroy the owned building resource family in valid dependency order.
// Invocation: render-owner retirement after submitted readers settle and recorded commands are
// discarded. Contract: failed gate changes nothing; shared VMA/device and borrowed geometry remain
// alive and caller-owned. Verification: normal/early shutdown guards and host failure-scope cleanup.
bool VulkanBuildingPass::shutdown(uint64_t completed, bool deviceLost) {
    if (!releaseTarget(completed,deviceLost)) return false;
    if (layout) api.vkDestroyPipelineLayout(device,layout,nullptr);
    lighting.shutdown(completed,deviceLost);
    layout = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE; physical = VK_NULL_HANDLE;
    lastUse = 0;
    return true;
}
}
