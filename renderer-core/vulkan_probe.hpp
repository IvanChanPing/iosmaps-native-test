#pragma once

#include "third_party/volk/volk.h"
#include <string>
#include <mutex>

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
    bool cpuDevice = false;   // N2: a CPU (software) device was accepted (debug diagnostic route only)
    std::string record() const;
};
// allowCpu (N2, debug-only live key TESTAPP_VK_ALLOW_CPU): also accept VK_PHYSICAL_DEVICE_TYPE_CPU (the emulator's
// lavapipe) for the developer Vulkan-vs-GLES comparison. Auto never selects Vulkan; release builds never pass true.
VulkanProbeResult probe_vulkan(bool allowCpu = false);
// Purpose: serialize volk's process-global instance dispatch across probe and WSI owners.
// Invocation: every native Vulkan entry, before loading an instance or using its functions.
// Contract: device tables remain per owner; no UI thread takes this driver-facing mutex.
// Verification: concurrent host probe/WSI dispatch tests and source ownership audit.
std::mutex& vulkan_dispatch_mutex();
// Caller serializes access to volk's global instance dispatch. Test entry after
// volkInitializeCustom; production calls this only under probe_vulkan's mutex.
VulkanProbeResult inspect_vulkan_loader(bool allowCpu = false);
}
