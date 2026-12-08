#pragma once

#include "third_party/volk/volk.h"
#include <string>

namespace iosmaps {
// Purpose: report preliminary capabilities without creating a window or selecting Vulkan.
// Invocation: serial probe worker through VulkanProbe; host tests inject volk's dispatch.
// Contract: no handles escape. Surface/pipeline/allocation/present acceptance comes later.
// Exact stage/result survive rejection, including incomplete enumeration and missing formats.
// Verification: verify_vulkan_probe exercises the production queries with injected dispatch.
struct VulkanProbeResult {
    bool ok = false;
    std::string stage = "loader";
    VkResult result = VK_SUCCESS;
    uint32_t loaderVersion = 0, deviceVersion = 0, driverVersion = 0;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkSampleCountFlags samples = 0;
    std::string device;
    std::string record() const;
};
VulkanProbeResult probe_vulkan();
// Caller serializes access to volk's global instance dispatch. Test entry after
// volkInitializeCustom; production calls this only under probe_vulkan's mutex.
VulkanProbeResult inspect_vulkan_loader();
}
