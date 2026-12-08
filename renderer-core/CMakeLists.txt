cmake_minimum_required(VERSION 3.22.1)
project(iosmaps_renderer LANGUAGES CXX)
# Purpose: decoder plus retained tile GPU submission in the existing JNI library.
# Contract: platform zlib/GLES3 only; no proprietary engine binary or new package.
# Verification: host GLES checks; Android compilation and UI acceptance pending.
add_library(iosmaps_renderer SHARED native_tile.cpp tile_wire.cpp dv3d.cpp dvas.cpp tmesh.cpp bldg142.cpp native_jni.cpp tile_gpu_jni.cpp)
target_compile_features(iosmaps_renderer PRIVATE cxx_std_17)
# Always optimise the native decoder/renderer (Claude 2026-12-01). The debug APK's CMake build type is Debug,
# which gives no -O flag (= -O0): the phone trace showed tile decoding at ~174 ms avg / 943 ms max. Box test on a
# real tile: -O0 700-800 ms vs -O2 ~100 ms, byte-identical output. -g stays for symbolised crash traces.
target_compile_options(iosmaps_renderer PRIVATE -O2)
# Persistent storage resolves its extension in the current EGL context; CPU copies
# use the platform C++ threading runtime, without a second GL context.
target_link_libraries(iosmaps_renderer PRIVATE z GLESv3 EGL android)
