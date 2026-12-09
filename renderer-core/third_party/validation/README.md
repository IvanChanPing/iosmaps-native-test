# Packaged Vulkan validation

Purpose: make the Khronos validation layer available to the explicit developer Vulkan test without changing device settings.

Invocation: the manual CI input `vk_validation` defaults to false. When true, the workflow downloads the pinned archive, verifies its SHA-256 and extracts only the arm64-v8a layer into the debug source set. `NATIVE_TEST_VK_VALIDATION` sets `BuildConfig.VULKAN_VALIDATION`; explicit Debug tests then request the layer. Normal Auto remains gated to GLES. A requested but missing layer rejects that validation session.

Contract: validation binaries are ignored by Git and never belong in snapshots or repository history. Opt-in CI packages only `android-demo/app/src/debug/jniLibs/arm64-v8a/libVkLayer_khronos_validation.so`; normal builds and release sources contain no layer. The APK stage asserts the exact expected layer-member list. Native validation and fault injection also require the Debug-only `IOSMAPS_VULKAN_DEBUG` definition. Do not copy layers to `src/main`, enable external layers, or change global graphics settings. The existing bounded native record queue and `DiagLog` uploader carry validation message identities. The hashes below record all supplied reference binaries; they do not mean CI packages all ABIs.

Upstream: KhronosGroup/Vulkan-ValidationLayers release `vulkan-sdk-1.4.304.1`, asset `android-binaries-1.4.304.1.zip`, supplied by the reviewer. Archive SHA-256: `f7b3688442437bc278f81cbbe1d78a701c32e9cdbaabcf136028d6097602fac6`. `LICENSE.txt` is copied unchanged from that tag; SHA-256 `ac7f9f4384d1cec4c318493e0614a68871a74a4ae6c1f592022b0b8b86690c71`.

| ABI | ELF class / machine | Library SHA-256 |
|---|---|---|
| arm64-v8a | ELF64 / AArch64 (183) | cabc42c8859c7f235bd78d8af1866bfc5fa428dfcba2caaab75c475df27c1cb5 |
| armeabi-v7a | ELF32 / ARM (40) | 7e3ddd5b9794d0fb15d766da5d511c31cb07c6e44024fd97be93fd82dee34c79 |
| x86_64 | ELF64 / x86-64 (62) | 2ec4088629b9f21d3c72a2f48bdaf702a2165fcda4722f4b80372ca3e5f97240 |
| x86 | ELF32 / i386 (3) | f3bf67f73ff39d6a37a3039ea1e731af6f096f44085e430e01582cfe4323d56a |

Verification: archive CRC, supplied archive/license hashes, each extracted ELF architecture, byte-for-byte archive comparison and debug-only source locations are checked on the host. Android compilation, final APK contents, layer loading and visible presentation are deferred to the authorized CI/phone test; these file checks do not prove them.

References: [Android packaged layers](https://developer.android.com/ndk/guides/graphics/validation-layer#vl-in-apk), [Android build variants](https://developer.android.com/build/build-variants).
