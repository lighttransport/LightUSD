# SPDX-License-Identifier: Apache-2.0
# Copyright 2024-Present Light Transport Entertainment Inc.
#
# Tydra - CMake build configuration

cmake_minimum_required(VERSION 3.10)

# Define tydra source files
set(TYDRA_SOURCES
    scene-preview.cc
    scene-preview-lod.cc
    scene-preview-cli.cc
    scene-preview-sample.cc
    scene-preview-light.cc
    scene-preview-photometry.cc
    scene-preview-index.cc
    scene-preview-source.cc
    scene-preview-geometry.cc
    scene-preview-write.cc
    scene-preview-native-volume.cc
    scene-preview-volume.cc
    chunk-storage.cc
    render-data.cc
    render-scene-validate.cc
    canonical-mesh.cc
    render-mesh-validate.cc
    render-scene-dump.cc
    gltf-export.cc
    mesh-index.cc
    obj-export.cc
    usd-export.cc
    scene-access.cc
    render-extract.cc
    render-converter.cc
    render-converter-saturating.cc
    render-converter-state.cc
    render-converter-sink.cc
    render-converter-geometry.cc
    render-converter-convert.cc
    render-converter-points.cc
    render-converter-volume.cc
    render-converter-particles.cc
    render-converter-curves.cc
    render-converter-clip.cc
    render-converter-tangents.cc
    render-converter-topology.cc
    kernel/sanitize-topology.cc
    kernel/triangulate.cc
    kernel/material-binding.cc
    kernel/skinning.cc
    kernel/dedup.cc
    kernel/morph.cc
    kernel/raytracing.cc
    kernel/corner-tangents.cc
    kernel/primvar.cc
    kernel/normals.cc
    kernel/tangents.cc
    kernel/transform.cc
    raytracing/raytracing-scene-build.cc
    raytracing/host-scene.cc
    render-converter-mesh-data.cc
    render-converter-primvars.cc
    render-converter-triangulate.cc
    render-converter-mesh.cc
    render-converter-preview.cc
    render-converter-shader-param.cc
    render-converter-texture.cc
    render-converter-animation.cc
  render-converter-lights.cc
  light-filter.cc
  render-converter-camera.cc
  render-converter-material.cc
  render-converter-mtlx-eval.cc
  render-converter-physics.cc
  render-converter-hierarchy.cc
  render-converter-bindings.cc
  render-converter-instancer.cc
  render-converter-assembly.cc
  render-converter-images.cc
  render-converter-instance-meshes.cc
  render-converter-generated.cc
  render-converter-bounds.cc
  render-converter-material-finalize.cc
  render-converter-light-linking.cc
    render-session.cc
    texture-cache.cc
    materialx.cc
    materialx-volume.cc
    ../external/lightrt/mtlxrender/color.c
    ../external/lightrt/mtlxrender/mtlx_doc.c
    ../external/lightrt/mtlxrender/mtlx_eval.c
    ../external/lightrt/mtlxrender/mtlx_xml.c
    ../external/lightrt/mtlxrender/texture.c
    urdf-to-usd.cc
    urdf-to-usd-support.cc
    urdf-to-usd-profile.cc
    urdf-to-usd-geometry.cc
    urdf-to-usd-physics.cc
    urdf-to-usd-extensions.cc
    urdf-to-usd-scene.cc
    urdf-to-usd-deformable.cc
    ../external/mikktspace/mikktspace.c
)

set(TYDRA_HEADERS
    scene-preview.hh
    chunked-array.hh
    render-data.hh
    render-scene-dump.hh
    mesh-index.hh
    obj-export.hh
    usd-export.hh
    scene-access.hh
    render-extract.hh
    render-converter.hh
    render-session.hh
    resource-budget.hh
    texture-cache.hh
    materialx.hh
    urdf-to-usd.hh
    urdf-payload.hh
)

# Prepend source directory to all files
list(TRANSFORM TYDRA_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
list(TRANSFORM TYDRA_HEADERS PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")

# Create static library
add_library(tydra STATIC
    ${TYDRA_SOURCES}
    ${TYDRA_HEADERS}
)
target_compile_features(tydra PRIVATE c_std_11)
target_compile_definitions(tydra PRIVATE LIGHTUSD_MTLX_STB_STATIC=1)
target_include_directories(tydra PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../external"
    "${CMAKE_CURRENT_SOURCE_DIR}/../external/lightrt/mtlxrender")
option(LIGHTUSD_TYDRA_USE_PCH "Use a precompiled header for Tydra C++ sources" ON)
if(LIGHTUSD_TYDRA_USE_PCH)
  target_precompile_headers(tydra PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_LIST_DIR}/pch.hh>")
  # Without this, clang embeds the header mtimes in the PCH and ccache cannot
  # cache any TU that uses it (CI sets the matching CCACHE_SLOPPINESS).
  target_compile_options(tydra PRIVATE
    "$<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:SHELL:-Xclang -fno-pch-timestamp>")
endif()

# Link to lightusd_core
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/lightusd-asset-import.cmake")
include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/lightusd-rb-solver.cmake)
target_link_libraries(tydra PUBLIC lightusd_asset_import lightusd_core lightusd_rb_solver)

if(NOT EMSCRIPTEN AND NOT TARGET lusdpreview)
  add_executable(lusdpreview "${CMAKE_CURRENT_LIST_DIR}/../../tools/lusdpreview/main.cc")
  target_link_libraries(lusdpreview PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
  if(TARGET lightusd)
    target_link_libraries(lusdpreview PRIVATE lightusd)
  else()
    # The standalone core product has no image I/O archive. Share the existing
    # decoder/resize implementation without introducing a legacy Stage link.
    add_library(lightusd_preview_images STATIC
      "${CMAKE_CURRENT_LIST_DIR}/../image-loader.cc"
      "${CMAKE_CURRENT_LIST_DIR}/../image-convert.cc"
      "${CMAKE_CURRENT_LIST_DIR}/../image-writer.cc"
      "${CMAKE_CURRENT_LIST_DIR}/../imageio/png-stream.cc"
      "${CMAKE_CURRENT_LIST_DIR}/../io-util.cc"
      "${CMAKE_CURRENT_LIST_DIR}/texture-util.cc"
      "${CMAKE_CURRENT_LIST_DIR}/../../tools/lusdpreview/image-resize-impl.cc")
    target_include_directories(lightusd_preview_images PRIVATE "${CMAKE_CURRENT_LIST_DIR}/..")
    target_compile_features(lightusd_preview_images PRIVATE cxx_std_17)
    option(LIGHTUSD_WITH_TIFF "Build native TIFF/DNG image support" ON)
    if(LIGHTUSD_WITH_TIFF)
      target_sources(lightusd_preview_images PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/../external/tiny_dng_loader.cc")
      target_compile_definitions(lightusd_preview_images PRIVATE LIGHTUSD_WITH_TIFF=1)
      # TinyDNG ZIP uses the shared miniz owner, not a second codec copy.
      target_link_libraries(lightusd_preview_images PUBLIC lightusd_tinyvdb)
    endif()
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/lightusd-native-exr.cmake")
    if(LIGHTUSD_WITH_EXR)
      target_compile_definitions(lightusd_preview_images PUBLIC LIGHTUSD_WITH_EXR=1 LIGHTUSD_EXR_V3=1)
      target_link_libraries(lightusd_preview_images PUBLIC lightusd_exr_codec)
    endif()
    if(LIGHTUSD_WITH_TEXTOOLS)
      target_compile_definitions(lightusd_preview_images PUBLIC LIGHTUSD_WITH_TEXTOOLS=1)
      target_link_libraries(lightusd_preview_images PUBLIC lightusd_textools)
    endif()
    target_link_libraries(lusdpreview PRIVATE lightusd_preview_images)
    # texture-cache.cc (in tydra) decodes and resizes images, so every consumer of
    # the standalone tydra archive needs these symbols, not just lusdpreview.
    target_link_libraries(tydra PUBLIC "$<BUILD_INTERFACE:lightusd_preview_images>")
    # liblightusd_c.so links tydra, so the image archive must be PIC.
    set_target_properties(lightusd_preview_images PROPERTIES POSITION_INDEPENDENT_CODE ON)
  endif()
  set_target_properties(lusdpreview PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  if(LIGHTUSD_BUILD_TESTS)
    add_executable(test_scene_preview "${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_scene_preview.cc")
    target_link_libraries(test_scene_preview PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
    if(TARGET lightusd_preview_images)
      target_link_libraries(test_scene_preview PRIVATE lightusd_preview_images)
    else()
      target_link_libraries(test_scene_preview PRIVATE ${LIGHTUSD_TARGET_STATIC})
    endif()
    add_test(NAME core_test_scene_preview COMMAND test_scene_preview)
    if(LIGHTUSD_WITH_TIFF AND TARGET lightusd_preview_images)
      add_executable(test_native_tiff "${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_native_tiff.cc")
      target_link_libraries(test_native_tiff PRIVATE tydra lightusd_preview_images)
      add_test(NAME core_test_native_tiff COMMAND test_native_tiff)
    endif()
    add_executable(test_scene_preview_compute "${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_scene_preview_compute.cc")
    target_link_libraries(test_scene_preview_compute PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
    if(TARGET lightusd_preview_images)
      target_link_libraries(test_scene_preview_compute PRIVATE lightusd_preview_images)
    else()
      target_link_libraries(test_scene_preview_compute PRIVATE ${LIGHTUSD_TARGET_STATIC})
    endif()
    add_test(NAME core_test_scene_preview_compute COMMAND test_scene_preview_compute cpu)
    add_executable(test_host_services "${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_host_services.cc")
    target_link_libraries(test_host_services PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
    if(TARGET lightusd_preview_images)
      target_link_libraries(test_host_services PRIVATE lightusd_preview_images)
    else()
      target_link_libraries(test_host_services PRIVATE ${LIGHTUSD_TARGET_STATIC})
    endif()
    add_test(NAME core_test_host_services COMMAND test_host_services)
    add_executable(test_scene_preview_photometry "${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_scene_preview_photometry.cc")
    target_link_libraries(test_scene_preview_photometry PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
    if(TARGET lightusd_preview_images)
      target_link_libraries(test_scene_preview_photometry PRIVATE lightusd_preview_images)
    else()
      target_link_libraries(test_scene_preview_photometry PRIVATE ${LIGHTUSD_TARGET_STATIC})
    endif()
    add_test(NAME core_test_scene_preview_photometry COMMAND test_scene_preview_photometry)
    add_executable(test_light_filter ${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_light_filter.cc)
    target_link_libraries(test_light_filter PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
    if(TARGET lightusd_preview_images)
      target_link_libraries(test_light_filter PRIVATE lightusd_preview_images)
    else()
      target_link_libraries(test_light_filter PRIVATE ${LIGHTUSD_TARGET_STATIC})
    endif()
    add_test(NAME core_test_light_filter COMMAND test_light_filter)
    add_executable(test_preview_light_assets ${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_preview_light_assets.cc)
    target_link_libraries(test_preview_light_assets PRIVATE ${LIGHTUSD_ALLOCATOR_LIB} tydra)
    if(TARGET lightusd_preview_images)
      target_link_libraries(test_preview_light_assets PRIVATE lightusd_preview_images)
    else()
      target_link_libraries(test_preview_light_assets PRIVATE ${LIGHTUSD_TARGET_STATIC})
    endif()
    add_test(NAME core_test_preview_light_assets COMMAND test_preview_light_assets)
  endif()
endif()

# Windows: GetProcessMemoryInfo (process RSS for the memory budget, see
# mem-budget.hh) lives in psapi. PUBLIC so every consumer (test_tydra,
# lusdview, lusdrender, tydra_to_renderscene) inherits the link automatically.
if(WIN32)
  target_link_libraries(tydra PUBLIC psapi)
endif()

# Keep Tydra on the repository C++17 baseline.
target_compile_features(tydra PUBLIC cxx_std_17)

if(LIGHTUSD_ENABLE_THREAD)
    target_compile_definitions(tydra PUBLIC LIGHTUSD_ENABLE_THREAD)
    target_link_libraries(tydra PUBLIC Threads::Threads)
endif()

# Set include directories
target_include_directories(tydra PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
    $<INSTALL_INTERFACE:include>
)

# Compiler warnings
if(MSVC)
    target_compile_options(tydra PRIVATE /W4)
    # Keep MSVC toolchain + STL compatibility checks from aborting the build on
    # older but still usable compiler versions.
    target_compile_definitions(tydra PRIVATE _ALLOW_COMPILER_AND_STL_VERSION_MISMATCH)
else()
    target_compile_options(tydra PRIVATE -Wall -Wextra -Wpedantic)
endif()

# tydra uses no C++ RTTI and no C++ exceptions; disable both. The
# LIGHTUSD_CXX_RTTI / _EXCEPTIONS variables are inherited from the parent project
# when built as a subdirectory (undefined -> disabled when built standalone).
if(NOT LIGHTUSD_CXX_RTTI)
    if(MSVC)
        target_compile_options(tydra PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/GR->)
    else()
        target_compile_options(tydra PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    endif()
endif()
if(NOT LIGHTUSD_CXX_EXCEPTIONS)
    if(MSVC)
        target_compile_options(tydra PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHs-c->)
    else()
        target_compile_options(tydra PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
    endif()
endif()

# No legacy Stage/schema dependency: both products embed these shared objects.
include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/lightusd-render-support.cmake")
lightusd_add_render_support()
target_sources(tydra PRIVATE
    $<TARGET_OBJECTS:lightusd_ptex_objects>
    $<TARGET_OBJECTS:lightusd_subdiv_objects>)

# Optional: Build test
option(LIGHTUSD_TYDRA_BUILD_TESTS "Build tests for Tydra" OFF)

if(LIGHTUSD_TYDRA_BUILD_TESTS)
    # src/ (LIGHTUSD_BUILD_TESTS) also defines test_tydra and
    # registers it with ctest; define it here only when that has not happened,
    # so enabling both options does not fail configure with a duplicate target.
    if(NOT TARGET test_tydra)
        add_executable(test_tydra
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_tydra.cc
        )
        target_link_libraries(test_tydra PRIVATE tydra lightusd_core)
        if(TARGET lightusd_preview_images)
            target_link_libraries(test_tydra PRIVATE lightusd_preview_images)
        elseif(TARGET lightusd)
            target_link_libraries(test_tydra PRIVATE lightusd)
        endif()
    endif()
    add_executable(skinning_points_dump
        ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/skinning-points-dump.cc)
    target_link_libraries(skinning_points_dump PRIVATE tydra lightusd_core)
endif()

if(LIGHTUSD_BUILD_FUZZERS)
    target_compile_options(tydra PRIVATE ${CORE_FUZZ_LIB_FLAGS})
    add_executable(fuzz_core_render
        ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/fuzzer/core_render_fuzzmain.cc)
    target_link_libraries(fuzz_core_render PRIVATE tydra lightusd_core)
    target_compile_options(fuzz_core_render PRIVATE ${CORE_FUZZ_BIN_FLAGS})
    target_link_options(fuzz_core_render PRIVATE ${CORE_FUZZ_BIN_FLAGS})
endif()

if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_BUILD_TESTS)
  add_executable(test_mesh_index ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_mesh_index.cc)
  target_link_libraries(test_mesh_index PRIVATE tydra)
  add_test(NAME core_mesh_index COMMAND test_mesh_index)
  add_executable(test_usd_export ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_usd_export.cc)
  target_link_libraries(test_usd_export PRIVATE tydra)
  add_test(NAME core_usd_export COMMAND test_usd_export)
  add_executable(test_obj_export ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_obj_export.cc)
  target_link_libraries(test_obj_export PRIVATE tydra)
  add_test(NAME core_obj_export COMMAND test_obj_export)
  add_executable(test_gltf_export ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_gltf_export.cc)
  target_link_libraries(test_gltf_export PRIVATE tydra)
  add_test(NAME core_gltf_export COMMAND test_gltf_export)
endif()

# Optional hardware preview compute; CPU builds retain no GPU dependency.
target_sources(tydra PRIVATE scene-preview-compute.cc)
option(LIGHTUSD_PREVIEW_GPU_COMPUTE "Enable optional GPU preview compute kernels" ON)
if(NOT EMSCRIPTEN AND LIGHTUSD_PREVIEW_GPU_COMPUTE)
  find_package(Vulkan QUIET)
  find_program(LIGHTUSD_PREVIEW_GLSLANG glslangValidator)
  if(Vulkan_FOUND AND LIGHTUSD_PREVIEW_GLSLANG)
    set(preview_spv "${CMAKE_CURRENT_BINARY_DIR}/scene-preview-compute-spv.hh")
    add_custom_command(OUTPUT "${preview_spv}"
      COMMAND "${LIGHTUSD_PREVIEW_GLSLANG}" -V --target-env vulkan1.1 -S comp
        --vn kPreviewComputeSpv -o "${preview_spv}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scene-preview-compute.comp"
      DEPENDS scene-preview-compute.comp scene-preview-kernel.inc VERBATIM)
    target_sources(tydra PRIVATE scene-preview-compute-vk.cc "${preview_spv}")
    target_compile_definitions(tydra PRIVATE LIGHTUSD_PREVIEW_VULKAN=1)
    target_include_directories(tydra SYSTEM PRIVATE ${Vulkan_INCLUDE_DIRS})
  endif()
  find_path(LIGHTUSD_PREVIEW_CUDA_INCLUDE cuda.h HINTS /usr/local/cuda/include)
  if(LIGHTUSD_PREVIEW_CUDA_INCLUDE AND UNIX)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/scene-preview-kernel.inc" preview_kernel_source)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/scene-preview-kernel-source.hh"
      "static const char kPreviewKernelSource[] = R\"kernel(${preview_kernel_source})kernel\";\n")
    target_sources(tydra PRIVATE scene-preview-compute-cuda.cc)
    target_include_directories(tydra PRIVATE "${LIGHTUSD_PREVIEW_CUDA_INCLUDE}")
    target_compile_definitions(tydra PRIVATE LIGHTUSD_PREVIEW_CUDA=1)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS scene-preview-kernel.inc)
  endif()
  target_include_directories(tydra PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

if(LIGHTUSD_BUILD_EXAMPLES)
  add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../examples/tydra_api
                   ${CMAKE_CURRENT_BINARY_DIR}/examples/tydra_api)
endif()

if(NOT EMSCRIPTEN AND LIGHTUSD_BUILD_EXAMPLES AND TARGET lightusd_textools)
  add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../examples/usd-texcomp
                   ${CMAKE_CURRENT_BINARY_DIR}/examples/usd-texcomp)
endif()

if(NOT EMSCRIPTEN AND LIGHTUSD_BUILD_EXAMPLES)
  add_executable(triangulation_method_example
    ${CMAKE_CURRENT_SOURCE_DIR}/../../examples/triangulation_method_example.cc)
  target_link_libraries(triangulation_method_example PRIVATE tydra)
  set_target_properties(triangulation_method_example PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  if(LIGHTUSD_BUILD_TESTS)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME core_triangulation_example
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/test-triangulation-example.py
          $<TARGET_FILE:triangulation_method_example>)
      set_tests_properties(core_triangulation_example PROPERTIES LABELS "core;examples;tydra")
    endif()
  endif()
endif()

if(LIGHTUSD_BUILD_TESTS)
  add_executable(test_rb_solver ${CMAKE_CURRENT_LIST_DIR}/../../tests/core/test_rb_solver.cc)
  target_link_libraries(test_rb_solver PRIVATE lightusd_rb_solver)
  add_test(NAME core_test_rb_solver COMMAND test_rb_solver)
endif()

# Phase 0 (Tydra refactor): canonical RenderScene serialization.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_render_scene_dump)
    add_executable(test_render_scene_dump ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_render_scene_dump.cc)
    target_link_libraries(test_render_scene_dump PRIVATE tydra lightusd_core)
    target_include_directories(test_render_scene_dump PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_render_scene_dump COMMAND test_render_scene_dump)
  endif()
endif()

# Phase 0 (Tydra refactor): golden capture + differential harness.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  add_library(tydra_diff_harness ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/diff_harness.cc)
  target_include_directories(tydra_diff_harness PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra)
  if(NOT TARGET test_tydra_diff)
    add_executable(test_tydra_diff ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_tydra_diff.cc)
    target_link_libraries(test_tydra_diff PRIVATE tydra_diff_harness)
    add_test(NAME core_tydra_diff COMMAND test_tydra_diff)
  endif()
  if(NOT TARGET golden_capture)
    add_executable(golden_capture ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/golden_capture.cc)
    target_link_libraries(golden_capture PRIVATE tydra lightusd_core ${LIGHTUSD_ALLOCATOR_LIB})
    target_include_directories(golden_capture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    if(TARGET lightusd)
      target_link_libraries(golden_capture PRIVATE lightusd)
    endif()
  endif()
endif()

# Phase 2 start: pure tydra::kernel.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_sanitize_topology)
    add_executable(test_sanitize_topology ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_sanitize_topology.cc)
    target_link_libraries(test_sanitize_topology PRIVATE tydra lightusd_core)
    target_include_directories(test_sanitize_topology PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_sanitize_topology COMMAND test_sanitize_topology)
  endif()
endif()

# Phase 3 start: USD -> raytracing projection (not legacy RaytracingScene).
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_raytracing_scene)
    add_executable(test_raytracing_scene ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/raytracing/test_raytracing_scene.cc)
    target_link_libraries(test_raytracing_scene PRIVATE tydra lightusd_core)
    target_include_directories(test_raytracing_scene PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    target_compile_definitions(test_raytracing_scene PRIVATE LIGHTUSD_TEST_USDA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/usda")
    add_test(NAME core_raytracing_scene COMMAND test_raytracing_scene)
  endif()
endif()

# Pure kernel::triangulate (corner map + material-subset remap).
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_triangulate_kernel)
    add_executable(test_triangulate_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_triangulate.cc)
    target_link_libraries(test_triangulate_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_triangulate_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_triangulate COMMAND test_triangulate_kernel)
  endif()
endif()

# Pure kernel::primvar domain/interpolation + indexed expansion.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_primvar_kernel)
    add_executable(test_primvar_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_primvar.cc)
    target_link_libraries(test_primvar_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_primvar_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_primvar COMMAND test_primvar_kernel)
  endif()
endif()

# Pure kernel::normals.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_normals_kernel)
    add_executable(test_normals_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_normals.cc)
    target_link_libraries(test_normals_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_normals_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_normals COMMAND test_normals_kernel)
  endif()
endif()

# Pure kernel::tangents (Lengyel per-vertex path).
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_tangents_kernel)
    add_executable(test_tangents_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_tangents.cc)
    target_link_libraries(test_tangents_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_tangents_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_tangents COMMAND test_tangents_kernel)
  endif()
endif()

# Pure kernel::transform.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_transform_kernel)
    add_executable(test_transform_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_transform.cc)
    target_link_libraries(test_transform_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_transform_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_transform COMMAND test_transform_kernel)
  endif()
endif()

# Lean-generated Tydra kernel conformance vectors.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_tydra_lean_vectors)
    add_executable(test_tydra_lean_vectors ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_tydra_lean_vectors.cc)
    target_link_libraries(test_tydra_lean_vectors PRIVATE tydra lightusd_core)
    target_include_directories(test_tydra_lean_vectors PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/..
      ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra)
    add_test(NAME core_tydra_lean_vectors COMMAND test_tydra_lean_vectors)
  endif()
endif()

# Tydra Lean reflection table.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_tydra_lean_reflection)
    add_executable(test_tydra_lean_reflection ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_tydra_lean_reflection.cc)
    target_link_libraries(test_tydra_lean_reflection PRIVATE lightusd_core)
    target_include_directories(test_tydra_lean_reflection PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_tydra_lean_reflection COMMAND test_tydra_lean_reflection)
  endif()
endif()

# Pure kernel::material-binding.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_material_binding_kernel)
    add_executable(test_material_binding_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_material_binding.cc)
    target_link_libraries(test_material_binding_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_material_binding_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_material_binding COMMAND test_material_binding_kernel)
  endif()
endif()

# Pure kernel::skinning.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_skinning_kernel)
    add_executable(test_skinning_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_skinning.cc)
    target_link_libraries(test_skinning_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_skinning_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_skinning COMMAND test_skinning_kernel)
  endif()
endif()

# Pure kernel::dedup.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_dedup_kernel)
    add_executable(test_dedup_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_dedup.cc)
    target_link_libraries(test_dedup_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_dedup_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_dedup COMMAND test_dedup_kernel)
  endif()
endif()

# Pure kernel::morph.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_morph_kernel)
    add_executable(test_morph_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_morph.cc)
    target_link_libraries(test_morph_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_morph_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_morph COMMAND test_morph_kernel)
  endif()
endif()

# Pure kernel::raytracing (ray/triangle + BVH parity).
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_raytracing_kernel)
    add_executable(test_raytracing_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_raytracing.cc)
    target_link_libraries(test_raytracing_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_raytracing_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_raytracing COMMAND test_raytracing_kernel)
  endif()
endif()

# Pure kernel::corner-tangents.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_corner_tangents_kernel)
    add_executable(test_corner_tangents_kernel ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/kernel/test_corner_tangents.cc)
    target_link_libraries(test_corner_tangents_kernel PRIVATE tydra lightusd_core)
    target_include_directories(test_corner_tangents_kernel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_kernel_corner_tangents COMMAND test_corner_tangents_kernel)
  endif()
endif()

# Shared Tydra HostScene + real-scene BVH parity.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_host_scene_parity)
    add_executable(test_host_scene_parity ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/raytracing/test_host_scene_parity.cc)
    target_link_libraries(test_host_scene_parity PRIVATE tydra lightusd_core)
    target_include_directories(test_host_scene_parity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    target_compile_definitions(test_host_scene_parity PRIVATE LIGHTUSD_TEST_USDA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/usda")
    add_test(NAME core_host_scene_parity COMMAND test_host_scene_parity)
  endif()
endif()

# Pure RenderScene consistency verifier.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_render_scene_validate)
    add_executable(test_render_scene_validate ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_render_scene_validate.cc)
    target_link_libraries(test_render_scene_validate PRIVATE tydra lightusd_core)
    target_include_directories(test_render_scene_validate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    target_compile_definitions(test_render_scene_validate PRIVATE LIGHTUSD_TEST_USDA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/usda")
    add_test(NAME core_render_scene_validate COMMAND test_render_scene_validate)
  endif()
endif()

# Pure RenderMesh invariant checker.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_render_mesh_validate)
    add_executable(test_render_mesh_validate ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_render_mesh_validate.cc)
    target_link_libraries(test_render_mesh_validate PRIVATE tydra lightusd_core)
    target_include_directories(test_render_mesh_validate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_render_mesh_validate COMMAND test_render_mesh_validate)
  endif()
endif()

# Corpus-wide RenderScene/RenderMesh validation over real fixtures.
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_render_scene_corpus)
    add_executable(test_render_scene_corpus ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_render_scene_corpus.cc)
    target_link_libraries(test_render_scene_corpus PRIVATE tydra lightusd_core)
    target_include_directories(test_render_scene_corpus PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    target_compile_definitions(test_render_scene_corpus PRIVATE LIGHTUSD_TEST_USDA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/usda")
    add_test(NAME core_render_scene_corpus COMMAND test_render_scene_corpus)
  endif()
endif()

# Canonical mesh view (unified index + corner map + material ranges).
if(LIGHTUSD_BUILD_TESTS OR LIGHTUSD_TYDRA_BUILD_TESTS)
  if(NOT TARGET test_canonical_mesh)
    add_executable(test_canonical_mesh ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/tydra/test_canonical_mesh.cc)
    target_link_libraries(test_canonical_mesh PRIVATE tydra lightusd_core)
    target_include_directories(test_canonical_mesh PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    add_test(NAME core_canonical_mesh COMMAND test_canonical_mesh)
  endif()
endif()
