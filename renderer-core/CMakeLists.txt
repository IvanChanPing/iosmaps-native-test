cmake_minimum_required(VERSION 3.22.1)
project(iosmaps_renderer LANGUAGES C CXX)
# Purpose: decoder plus retained tile GPU submission in the existing JNI library.
# Contract: platform zlib/GLES3 only; no proprietary engine binary or new package.
# Verification: host GLES checks; Android compilation and UI acceptance pending.
add_library(iosmaps_renderer SHARED native_tile.cpp tile_wire.cpp dv3d.cpp dvas.cpp tmesh.cpp bldg142.cpp native_jni.cpp tile_gpu_jni.cpp engine_jni.cpp)
target_compile_features(iosmaps_renderer PRIVATE cxx_std_17)
# Always optimise the native decoder/renderer (Claude 2026-12-01). The debug APK's CMake build type is Debug,
# which gives no -O flag (= -O0): the phone trace showed tile decoding at ~174 ms avg / 943 ms max. Box test on a
# real tile: -O0 700-800 ms vs -O2 ~100 ms, byte-identical output. -g stays for symbolised crash traces.
target_compile_options(iosmaps_renderer PRIVATE -O2)
target_link_libraries(iosmaps_renderer PRIVATE z GLESv3)

# Purpose: the new native engine (engine/, Claude 2026-12-10, stage W1 of the working-test-app plan): Apple manifest,
# tile auth, satellite/asset CDN signing, asset gzip unwrap, DvMt material/atlas parsing, frame hold/fade rules.
# Copied from cx-impl-b2/engine-keep/new, where Java-oracle and live-Apple host checks live (tests are not shipped).
# Contract: W1 only compiles and links it; nothing calls it yet, so the app behaves exactly as before.
# Library: BoringSSL pinned to one commit, built static with hidden symbols (Android forbids apps from using the
# platform libcrypto; BoringSSL INCORPORATING.md: -fvisibility=hidden when other copies may exist) + NDK zlib.
# Go/Perl are not needed: BoringSSL ships pre-generated sources; Go is only for its tests (BUILD_TESTING OFF).
include(FetchContent)
set(IOSMAPS_BORINGSSL_COMMIT e03ce00244c9e38f60a52245d3c8a4e4669780ea)   # google/boringssl main, 2026-12-10
FetchContent_Declare(iosmaps_boringssl
    URL "https://github.com/google/boringssl/archive/${IOSMAPS_BORINGSSL_COMMIT}.tar.gz"
    URL_HASH SHA256=0fd24e1e93f199c443718d964881a43380dd6b628a49078b1af22dcddd01d8cd)
FetchContent_GetProperties(iosmaps_boringssl)
if(NOT iosmaps_boringssl_POPULATED)
  FetchContent_Populate(iosmaps_boringssl)
  set(BUILD_TESTING OFF CACHE BOOL "BoringSSL tests need Go; not built in the app" FORCE)
  set(BUILD_SHARED_LIBS OFF)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  set(CMAKE_C_VISIBILITY_PRESET hidden)
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
  set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
  add_subdirectory("${iosmaps_boringssl_SOURCE_DIR}" "${iosmaps_boringssl_BINARY_DIR}" EXCLUDE_FROM_ALL)
  # Only BoringSSL gets these: the JNI libraries defined below keep CMake's defaults (default visibility).
  unset(BUILD_SHARED_LIBS)
  unset(CMAKE_POSITION_INDEPENDENT_CODE)
  unset(CMAKE_C_VISIBILITY_PRESET)
  unset(CMAKE_CXX_VISIBILITY_PRESET)
  unset(CMAKE_VISIBILITY_INLINES_HIDDEN)
endif()
add_library(iosmaps_engine STATIC engine/apple_client.cpp engine/apple_crypto.cpp engine/apple_url.cpp
    engine/apple_satellite.cpp engine/apple_asset.cpp engine/dvmt.cpp engine/frame_rules.cpp)
target_compile_features(iosmaps_engine PRIVATE cxx_std_17)
set_target_properties(iosmaps_engine PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_compile_options(iosmaps_engine PRIVATE -O2 -Wall -Wextra)
target_include_directories(iosmaps_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/engine")
target_link_libraries(iosmaps_engine PUBLIC crypto z)
target_link_libraries(iosmaps_renderer PRIVATE iosmaps_engine)

# Purpose: optional probe/WSI plus flat/path/fade/queue owners, isolated from GLES startup.
# Invocation: VulkanProbe or diagnostic VulkanClearSession loads this library on API29+.
# Contract: volk owns runtime resolution; never add a Vulkan link dependency to either
# target. The preliminary probe creates no surface; only the explicit diagnostic session
# owns WSI and the opaque diagnostic path. Full scene/path/fade/queue integration is a later gate.
# Validation/fault injection are restricted to Debug builds.
# Verification: host probe matrix, JNI syntax and ELF dependency checks; Android build via CI.
add_library(iosmaps_vulkan SHARED vulkan_probe.cpp vulkan_clear.cpp vulkan_flat.cpp vulkan_path.cpp vulkan_fade.cpp vulkan_resource_queue.cpp vulkan_map.cpp vulkan_memory.cpp vulkan_satellite.cpp vulkan_building.cpp vulkan_davinci_lighting.cpp vulkan_tree.cpp vulkan_jni.cpp third_party/volk/volk.c)
target_compile_features(iosmaps_vulkan PRIVATE cxx_std_17)
target_compile_options(iosmaps_vulkan PRIVATE -O2)
target_compile_definitions(iosmaps_vulkan PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR)
target_compile_definitions(iosmaps_vulkan PRIVATE $<$<CONFIG:Debug>:IOSMAPS_VULKAN_DEBUG>)
target_link_libraries(iosmaps_vulkan PRIVATE android log dl)

# Purpose: compile Vulkan GLSL offline with the NDK's existing host shader compiler.
# Invocation: optional Vulkan target build; Contract: Vulkan1.1, explicit stage/binding
# source, generated C words only in the build tree. No runtime GLSL parser or Vulkan link.
# Verification: host shader target, spirv-val and real-data GPU verifier; Android via CI.
find_program(IOSMAPS_GLSLC NAMES glslc HINTS "${CMAKE_ANDROID_NDK}/shader-tools/linux-x86_64" REQUIRED)
set(IOSMAPS_VK_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android-demo/app/src/main/shaders")
set(IOSMAPS_VK_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/vulkan-shaders")
foreach(family flat path fade sat building tree)
  foreach(stage vert frag)
    set(output "${IOSMAPS_VK_GENERATED}/${family}.${stage}.inc")
    add_custom_command(OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${IOSMAPS_VK_GENERATED}"
        COMMAND "${IOSMAPS_GLSLC}" --target-env=vulkan1.1 -Werror -O -mfmt=c
            "${IOSMAPS_VK_SHADER_DIR}/${family}.${stage}" -o "${output}"
        DEPENDS "${IOSMAPS_VK_SHADER_DIR}/${family}.${stage}" "${IOSMAPS_VK_SHADER_DIR}/${family}_push.glsl"
                "${IOSMAPS_VK_SHADER_DIR}/map_position.glsl"
                "${IOSMAPS_VK_SHADER_DIR}/davinci_lighting.glsl"   # building.frag include (shared DaVinci lighting, Step 7c)
        VERBATIM)
    list(APPEND IOSMAPS_VK_SHADER_OUTPUTS "${output}")
  endforeach()
endforeach()
add_custom_target(iosmaps_vk_shaders DEPENDS ${IOSMAPS_VK_SHADER_OUTPUTS})
add_dependencies(iosmaps_vulkan iosmaps_vk_shaders)
target_include_directories(iosmaps_vulkan PRIVATE "${IOSMAPS_VK_GENERATED}")
target_include_directories(iosmaps_vulkan SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vma")
