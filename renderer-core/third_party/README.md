# Optional Vulkan dependencies

These upstream files are vendored unchanged; keep their adjacent licenses.

| Library | Pinned source | Use |
|---|---|---|
| volk | `zeux/volk`, tag `vulkan-sdk-1.4.304.1`, tag SHA prefix `0b17a763` | Runtime loading in the separate optional JNI library |
| Vulkan Memory Allocator | `GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator`, tag `v3.5.0` | Reserved for the later mapped/staged resource owner; not compiled by the probe |

SHA-256 of the supplied upstream files:

```text
e85b35831f01da6aa8c029f0a06a0468be143534babe9014e37ee03bf078bf36  volk/LICENSE.md
40a6ed31067b244b97c444e866876746574d3c3ad1c9bb9fac1588e2b4160628  volk/volk.c
45dc84d3055048e181516a7caa0029cc54d1db6d5dbc5e8ff1017ac0720bf0c1  volk/volk.h
52df2c03d6cfc9ffec13c9d3626c530fc9ce0cbe41d5ea3d10cd46edeb1aeb38  vma/LICENSE.txt
41a5897caee36a46d636873a1f6a2518371d4d419cd299d40457e63bde64ecea  vma/vk_mem_alloc.h
```

Verification: byte comparison against the supplied manifest, host syntax and capability
tests against the existing NDK r28 Vulkan headers. The decoder/GLES target does not
link to these files or to the optional Vulkan library. Do not link `libvulkan` when
using volk. Android packaging/link verification belongs to the CI build.
