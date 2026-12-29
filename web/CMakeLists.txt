# Assume this project is invoked by emcmake.
cmake_minimum_required(VERSION 3.16)

# cmake modules
list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/../cmake)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)
include(LightUSDWasm)
#list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/../../cmake/sanitizers)
#find_package(Sanitizers) # Address sanitizer (-DSANITIZE_ADDRESS=ON)


option(LIGHTUSD_WASM64 "Use wasm64(memory64). Available only for Chrome and Firefox as of 2025 Jul" OFF)
option(LIGHTUSD_WASM_DEBUG "Enable WASM debug mode with source maps and assertions" OFF)
option(LIGHTUSD_WASM_SIMD "Enable WebAssembly SIMD (128-bit, widely supported since 2021)" ON)
# Overrides the allocator of the core module (-sMALLOC=...): dlmalloc,
# emmalloc or mimalloc. Empty keeps the default, dlmalloc (wasm32 and wasm64):
# measured ~2% faster than emmalloc at ~1% less heap for +5.6 KB of code.
# mimalloc is ~9-12% faster but commits 21-45% more heap (up to 2x on small
# scenes), so it is opt-in for speed-first or multithreaded builds.
# See doc/large-scene.md §10.26.
set(LIGHTUSD_WASM_MALLOC "" CACHE STRING "Override -sMALLOC for the core module (dlmalloc, emmalloc, mimalloc)")
option(LIGHTUSD_WASM_RELAXED_SIMD "Enable WebAssembly Relaxed SIMD (requires recent browsers)" OFF)
option(LIGHTUSD_WASM_WITH_EXR "Include bounded EXR decoding and encoding in the core WASM module" ON)
option(LIGHTUSD_WASM_COROUTINE "Enable legacy C++20 coroutine async loading" ON)
option(LIGHTUSD_WITH_XATLAS "Include the vendored xatlas UV atlas generator" ON)
# Core is the published product. Legacy is opt-in and compile-only; mcp
# is the MCP server module.
set(LIGHTUSD_WASM_PRODUCT "core" CACHE STRING
    "WASM product to build: core, legacy, or mcp")
set_property(CACHE LIGHTUSD_WASM_PRODUCT PROPERTY STRINGS core legacy mcp)

if (NOT LIGHTUSD_WASM_PRODUCT STREQUAL "legacy" AND
    NOT LIGHTUSD_WASM_PRODUCT STREQUAL "core" AND
    NOT LIGHTUSD_WASM_PRODUCT STREQUAL "mcp")
  message(FATAL_ERROR
    "LIGHTUSD_WASM_PRODUCT must be core, legacy, or mcp (got '${LIGHTUSD_WASM_PRODUCT}')")
endif()
if (LIGHTUSD_WASM_PRODUCT STREQUAL "legacy")
  # The legacy WASM bindings link lightusd_legacy_static from the root project.
  set(LIGHTUSD_BUILD_LEGACY ON CACHE BOOL
      "Legacy implementation required by the selected WASM product" FORCE)
  set(LIGHTUSD_WITH_LEGACY_TYDRA ON CACHE BOOL
      "Legacy Tydra scene converter required by the selected WASM product" FORCE)
  message(DEPRECATION
    "The legacy WASM product is compile-only and not published; use LIGHTUSD_WASM_PRODUCT=core.")
endif()

if (LIGHTUSD_WASM_PRODUCT STREQUAL "mcp")
  if (LIGHTUSD_WASM64)
    set(BUILD_TARGET "lightusd_mcp_64")
  else()
    set(BUILD_TARGET "lightusd_mcp")
  endif()
elseif (LIGHTUSD_WASM_PRODUCT STREQUAL "core")
  if (LIGHTUSD_WASM64)
    set(BUILD_TARGET "lightusd_64")
  else()
    set(BUILD_TARGET "lightusd")
  endif()
elseif (LIGHTUSD_WASM64)
  set(BUILD_TARGET "lightusd_legacy_64")
else()
  set(BUILD_TARGET "lightusd_legacy")
endif()

project(${BUILD_TARGET} CXX C)

include(CTest)
option(LIGHTUSD_WASM_BROWSER_REGRESSION_TESTS
       "Register host-browser WASM regression tests with CTest" ON)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "LightUSD WASM: CMAKE_BUILD_TYPE not set; defaulting to MinSizeRel.")
  set(CMAKE_BUILD_TYPE "MinSizeRel" CACHE STRING
      "Build type (Debug|Release|RelWithDebInfo|MinSizeRel)" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
      "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# Only the legacy Embind async loader requires native coroutines. Combined
# async loading uses C++17 tasks stepped by the JavaScript event loop.
if (LIGHTUSD_WASM_PRODUCT STREQUAL "legacy" AND LIGHTUSD_WASM_COROUTINE)
  set(CMAKE_CXX_STANDARD 20)
else()
  set(CMAKE_CXX_STANDARD 17)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# SIMD configuration
# WebAssembly SIMD is widely supported (Chrome 91+, Firefox 89+, Safari 16.4+, Edge 91+)
# See: https://caniuse.com/wasm-simd
set(LIGHTUSD_SIMD_FLAGS "")
if (LIGHTUSD_WASM_SIMD)
  message(STATUS "LightUSD WASM: SIMD enabled (-msimd128)")
  set(LIGHTUSD_SIMD_FLAGS "-msimd128")
  if (LIGHTUSD_WASM_RELAXED_SIMD)
    message(STATUS "LightUSD WASM: Relaxed SIMD enabled (-mrelaxed-simd)")
    set(LIGHTUSD_SIMD_FLAGS "${LIGHTUSD_SIMD_FLAGS} -mrelaxed-simd")
  endif()
else()
  # No wasm SIMD: also force the core parser's scanner onto its scalar path so
  # Backend() honestly reports "scalar" (the SSE2/NEON gates are inert on wasm
  # anyway, but keep one SIMD knob coherent across the build).
  add_compile_definitions(LIGHTUSD_DISABLE_SIMD)
endif()

set(LIGHTUSD_WASM_COMMON_COMPILE_OPTIONS "")
if (LIGHTUSD_SIMD_FLAGS)
  separate_arguments(LIGHTUSD_SIMD_OPTIONS NATIVE_COMMAND "${LIGHTUSD_SIMD_FLAGS}")
  list(APPEND LIGHTUSD_WASM_COMMON_COMPILE_OPTIONS ${LIGHTUSD_SIMD_OPTIONS})
endif()

if (LIGHTUSD_WASM64)
  list(APPEND LIGHTUSD_WASM_COMMON_COMPILE_OPTIONS "-sMEMORY64=1")
endif()

# Default browser gates use only core. Legacy comparisons remain manual,
# opt-in checks and must not be registered by a core build.
if (BUILD_TESTING AND LIGHTUSD_WASM_BROWSER_REGRESSION_TESTS AND
    LIGHTUSD_WASM_PRODUCT STREQUAL "core")
  if(CMAKE_CROSSCOMPILING_EMULATOR)
    list(GET CMAKE_CROSSCOMPILING_EMULATOR 0 _lightusd_node_emulator)
    get_filename_component(_lightusd_node_hint "${_lightusd_node_emulator}" DIRECTORY)
  endif()
  find_program(LIGHTUSD_NODE_EXECUTABLE NAMES node nodejs HINTS "${_lightusd_node_hint}")
  find_program(LIGHTUSD_CHROME_EXECUTABLE
               NAMES google-chrome-stable google-chrome chromium chromium-browser)
  if(LIGHTUSD_NODE_EXECUTABLE)
    add_test(NAME wasm-regression-full
      COMMAND "${LIGHTUSD_NODE_EXECUTABLE}"
              "${PROJECT_SOURCE_DIR}/js/tests/run-regression.mjs" --profile full)
    set_tests_properties(wasm-regression-full PROPERTIES
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/js"
      TIMEOUT 3600 RUN_SERIAL TRUE LABELS "wasm;browser;physics;regression")
    if(LIGHTUSD_WASM64)
      set_property(TEST wasm-regression-full APPEND PROPERTY ENVIRONMENT LIGHTUSD_WASM64=1)
    endif()
    if(LIGHTUSD_CHROME_EXECUTABLE)
      set_property(TEST wasm-regression-full APPEND PROPERTY ENVIRONMENT
        "PUPPETEER_EXECUTABLE_PATH=${LIGHTUSD_CHROME_EXECUTABLE}")
    endif()
    foreach(_lightusd_loader_test IN ITEMS texture-compression basis-ktx2)
      add_test(NAME wasm-js-loader-${_lightusd_loader_test}
        COMMAND "${LIGHTUSD_NODE_EXECUTABLE}"
          "${PROJECT_SOURCE_DIR}/js/tests/loader-utils-${_lightusd_loader_test}.mjs")
      set_tests_properties(wasm-js-loader-${_lightusd_loader_test} PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/js"
        TIMEOUT 60 LABELS "wasm;texture;regression")
    endforeach()
    if(LIGHTUSD_CHROME_EXECUTABLE AND
        EXISTS "${PROJECT_SOURCE_DIR}/js/node_modules/puppeteer/package.json" AND
        EXISTS "${PROJECT_SOURCE_DIR}/js/node_modules/vite/bin/vite.js")
      add_test(NAME wasm-regression-colorspace-pixel-readback
        COMMAND "${LIGHTUSD_NODE_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/js/tests/colorspace-render-batch.mjs")
      set_tests_properties(wasm-regression-colorspace-pixel-readback PROPERTIES
        ENVIRONMENT "PUPPETEER_EXECUTABLE_PATH=${LIGHTUSD_CHROME_EXECUTABLE};LIGHTUSD_COLORSPACE_OUTPUT=${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/colorspace"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/js"
        TIMEOUT 120 RUN_SERIAL TRUE LABELS "wasm;colorspace;browser;pixel;regression")
    endif()
  endif()
endif()

if (CMAKE_BUILD_TYPE STREQUAL "Debug")

  if (LIGHTUSD_WASM_DEBUG)
    # Enhanced debug mode with source maps
    if (LIGHTUSD_WASM64)
      set(CMAKE_CXX_FLAGS_DEBUG "-g -gsource-map -sMEMORY64 ${LIGHTUSD_SIMD_FLAGS}")
      set(CMAKE_C_FLAGS_DEBUG "-g -gsource-map -sMEMORY64 ${LIGHTUSD_SIMD_FLAGS}")
    else()
      set(CMAKE_CXX_FLAGS_DEBUG "-g -gsource-map ${LIGHTUSD_SIMD_FLAGS}")
      set(CMAKE_C_FLAGS_DEBUG "-g -gsource-map ${LIGHTUSD_SIMD_FLAGS}")
    endif()
  else()
    # Standard debug mode
    if (LIGHTUSD_WASM64)
      set(CMAKE_CXX_FLAGS_DEBUG "-g4 -sMEMORY64 ${LIGHTUSD_SIMD_FLAGS}")
      set(CMAKE_C_FLAGS_DEBUG "-g4 -sMEMORY64 ${LIGHTUSD_SIMD_FLAGS}")
    else()
      set(CMAKE_CXX_FLAGS_DEBUG "-g4 ${LIGHTUSD_SIMD_FLAGS}")
      set(CMAKE_C_FLAGS_DEBUG "-g4 ${LIGHTUSD_SIMD_FLAGS}")
    endif()
  endif()

else()

  add_compile_options(${LIGHTUSD_WASM_COMMON_COMPILE_OPTIONS})

  if (CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    # Keep CMake's default MinSizeRel flags off the command line. CMake uses
    # -Os for MinSizeRel, which would otherwise mix with the explicit -Oz.
    set(CMAKE_CXX_FLAGS_MINSIZEREL "")
    set(CMAKE_C_FLAGS_MINSIZEREL "")

    add_compile_options("-Oz")
    add_compile_definitions(NDEBUG)
  endif()
endif()

option(LIGHTUSD_WASM_LTO "Use link-time optimization for size-focused WASM releases" OFF)
if(LIGHTUSD_WASM_LTO AND CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
  add_compile_options(-flto)
  add_link_options(-flto)
endif()

if (NOT EMSCRIPTEN)
  message(FATAL "Must be compiled with emscripten")
endif()


option(LIGHTUSD_WASM_DEMODEV "Demo developer mode(install WASM modules to demo/node_modules/lightusd." OFF)
set(LIGHTUSD_WASM_OUTPUT_DIRECTORY "" CACHE PATH
    "Override generated JS/WASM output directory (empty uses the product default)")
if (LIGHTUSD_WASM_DEMODEV)
  message(STATUS "demodev build")
endif()

# WASM/browser builds intentionally keep C++ threading disabled by default. Do
# not pull in Emscripten pthreads/SharedArrayBuffer unless a future explicit
# browser-threading build option opts into it.
set(LIGHTUSD_ENABLE_THREAD OFF CACHE BOOL "Disable std::thread paths for default WASM builds" FORCE)
# Every WASM product: a "shared" C API is a static archive under Emscripten and
# would collide with lightusd_c (liblightusd_c.a).
set(LIGHTUSD_BUILD_SHARED_C_API OFF CACHE BOOL "Do not build a shared C API in WASM" FORCE)
set(LIGHTUSD_LEGACY_ENABLE_THREAD OFF CACHE BOOL "Disable legacy std::thread paths for default WASM builds" FORCE)

if (LIGHTUSD_WASM_PRODUCT STREQUAL "mcp")
  # The MCP server product: a separate module so the core scene module
  # stays lean. Built on the core C API; no render conversion.
  message(STATUS "LightUSD WASM: building the MCP server module")
  set(LIGHTUSD_ENABLE_THREAD OFF CACHE BOOL "Disable core std::thread paths for WASM" FORCE)
  set(LIGHTUSD_BUILD_SHARED_C_API OFF CACHE BOOL "Do not build a shared C API in WASM" FORCE)
  set(LIGHTUSD_WITH_TYDRA OFF CACHE BOOL "The MCP server needs no render conversion" FORCE)
  set(LIGHTUSD_WITH_MCP_SERVER ON CACHE BOOL "Build the MCP server library" FORCE)
  add_subdirectory(${PROJECT_SOURCE_DIR}/../src lightusd_core_build EXCLUDE_FROM_ALL)

  add_executable(lightusd_mcp_wasm binding-mcp.cc)
  target_link_libraries(lightusd_mcp_wasm PRIVATE lightusd_mcp)
  # Untrusted tool arguments: JSON type errors are thrown and reported as
  # tool errors, so this module keeps C++ exceptions.
  target_compile_options(lightusd_mcp_wasm PRIVATE -fexceptions)
  set_property(TARGET lightusd_mcp_wasm APPEND PROPERTY LINK_DEPENDS
    "${PROJECT_SOURCE_DIR}/mcp-api.js")

  set(OUTPUT_WASM_DIR ${PROJECT_SOURCE_DIR}/js/src/lightusd/)
  if(LIGHTUSD_WASM_OUTPUT_DIRECTORY)
    set(OUTPUT_WASM_DIR "${LIGHTUSD_WASM_OUTPUT_DIRECTORY}")
  endif()
  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(LIGHTUSD_MCP_EMCC_LINK_FLAGS "-g ")
  elseif (CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    set(LIGHTUSD_MCP_EMCC_LINK_FLAGS "-Oz ")
  else()
    set(LIGHTUSD_MCP_EMCC_LINK_FLAGS "")
  endif()
  string(APPEND LIGHTUSD_MCP_EMCC_LINK_FLAGS "-fexceptions \
     -sENVIRONMENT='web,worker,node' \
     -sALLOW_MEMORY_GROWTH=1 \
     -sSTACK_SIZE=512000 \
     -sFILESYSTEM=0 \
     -sWASM_BIGINT=1 \
     -sMODULARIZE=1 -sEXPORT_ES6 -sEXPORT_NAME=createLightUSDMCP \
     -sINVOKE_RUN=0 \
     -sEXPORTED_FUNCTIONS=['_malloc','_free'] \
     -sEXPORTED_RUNTIME_METHODS=['UTF8ToString','stringToNewUTF8'] \
     --post-js \"${PROJECT_SOURCE_DIR}/mcp-api.js\"")
  if (LIGHTUSD_WASM64)
    string(APPEND LIGHTUSD_MCP_EMCC_LINK_FLAGS " -sMEMORY64 -sMAXIMUM_MEMORY=16GB")
  endif()
  set_target_properties(
      lightusd_mcp_wasm
      PROPERTIES OUTPUT_NAME ${BUILD_TARGET}
                 SUFFIX ".js"
                 RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR}
                 LINK_FLAGS "${LIGHTUSD_MCP_EMCC_LINK_FLAGS}")
  return()
endif()

if (LIGHTUSD_WASM_PRODUCT STREQUAL "core")
  message(STATUS "LightUSD WASM: building the core module with Tydra")
  set(LIGHTUSD_TYDRA_TOOLS OFF CACHE BOOL "Browser conversion only" FORCE)
  set(LIGHTUSD_CXX_RTTI OFF CACHE BOOL "Disable RTTI in core and Tydra libraries" FORCE)
  set(LIGHTUSD_CXX_EXCEPTIONS OFF CACHE BOOL "Disable C++ exceptions in core and Tydra libraries" FORCE)
  set(LIGHTUSD_ENABLE_THREAD OFF CACHE BOOL "Disable core std::thread paths for WASM" FORCE)
  set(LIGHTUSD_BUILD_SHARED_C_API OFF CACHE BOOL
      "Do not build a shared C API in WASM" FORCE)

  add_subdirectory(${PROJECT_SOURCE_DIR}/../src lightusd_core_build EXCLUDE_FROM_ALL)

  # Shared by the core module and the Tydra feature: the render/asset/layer
  # C dispatch owns its objects inside whichever module compiles it.
  set(LIGHTUSD_CORE_BINDING_SOURCES
binding-udim.cc binding-core-udim.cc
    ${PROJECT_SOURCE_DIR}/../src/imageio/png-stream.cc
    ${PROJECT_SOURCE_DIR}/../src/udim-core-layer.cc
    ${PROJECT_SOURCE_DIR}/../src/udim-layer.cc
    ${PROJECT_SOURCE_DIR}/../src/udim-layer-geometry.cc
    ${PROJECT_SOURCE_DIR}/../src/udim-bake.cc
    ${PROJECT_SOURCE_DIR}/../src/usdz/material-atlas.cc
    ${PROJECT_SOURCE_DIR}/../src/udim-mesh.cc
    binding-core.cc binding-core-scene.cc
    binding-core-layer.cc
    binding-core-layer-json-import.cc
    binding-core-layer-json-export.cc
    binding-core-layer-inspect.cc
    binding-core-api.cc binding-slots.c
    binding-core-image.cc
    binding-image-convert.cc
    ${PROJECT_SOURCE_DIR}/../src/image-convert.cc
    ${PROJECT_SOURCE_DIR}/../src/tydra/texture-util.cc
    ${PROJECT_SOURCE_DIR}/../tools/lusdpreview/image-resize-impl.cc
    binding-core-assets.cc
    binding-core-util.cc
    ${PROJECT_SOURCE_DIR}/../src/image-loader.cc
    ${PROJECT_SOURCE_DIR}/../src/image-writer.cc
    material-serializer.cc)

  set(LIGHTUSD_RENDER_BINDING_SOURCES
    binding-core-render-lifecycle.cc
    binding-core-render-query-geometry.cc
    binding-core-render-query-scene.cc
    binding-core-render-query-volume.cc
    binding-core-render-query-shading.cc
    binding-core-render-query-animation.cc
    binding-core-render-assets.cc
    binding-core-render-primvars.cc
    binding-core-render-outputs.cc
    binding-core-render-mesh-helpers.cc
    binding-core-render-mesh.cc
    binding-core-render-material-key.cc
    binding-core-render-material.cc
    binding-core-render-merge.cc
    binding-core-render-material-output.cc
    binding-core-flatten.cc
    binding-core-api-render.cc)

  # Render/flatten C exports live only in the Tydra feature; core keeps the
  # non-render object dispatch (converter, assets, layers, diff).
  # Compile common bindings once per pointer width. Each factory still
  # instantiates a separate heap, even when sharing a compact binary.
  add_library(lightusd_wasm_bindings OBJECT ${LIGHTUSD_CORE_BINDING_SOURCES}
    binding-exr-bridge.cc ../src/sha256.cc binding-feature.c)
  lightusd_wasm_apply_common(lightusd_wasm_bindings)
  target_include_directories(lightusd_wasm_bindings PRIVATE ../src)
  target_link_libraries(lightusd_wasm_bindings PRIVATE lightusd_c lightusd_core)
  target_compile_options(lightusd_wasm_bindings PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
  if(TARGET lightusd_textools)
    target_compile_definitions(lightusd_wasm_bindings PRIVATE LIGHTUSD_WITH_TEXTOOLS=1)
    target_link_libraries(lightusd_wasm_bindings PRIVATE lightusd_textools)
  endif()
  option(LIGHTUSD_WASM_COMPACT "Share one WASM binary across core, Tydra and validator factories" OFF)
  if(LIGHTUSD_WASM_COMPACT AND NOT LIGHTUSD_WASM_OUTPUT_DIRECTORY)
    set(LIGHTUSD_WASM_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/compact")
  endif()
  add_library(lightusd_feature_memory OBJECT binding-feature-memory.c)
  lightusd_wasm_apply_common(lightusd_feature_memory)
  set_target_properties(lightusd_feature_memory PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
  if(NOT LIGHTUSD_WASM_COMPACT)
    add_executable(lightusd_core_wasm binding-core-factory.cc
      $<TARGET_OBJECTS:lightusd_wasm_bindings>)
    target_compile_definitions(lightusd_core_wasm PRIVATE LIGHTUSD_WASM_CORE_ONLY=1)
  endif()
  set_source_files_properties(${PROJECT_SOURCE_DIR}/../src/image-writer.cc PROPERTIES
    COMPILE_DEFINITIONS "LIGHTUSD_EXR_EXTERNAL=1;LIGHTUSD_NO_STB_IMAGE_WRITE_IMPLEMENTATION=1")
  set_source_files_properties(${PROJECT_SOURCE_DIR}/../src/image-loader.cc PROPERTIES
    COMPILE_DEFINITIONS "LIGHTUSD_EXR_EXTERNAL=1")
  if (LIGHTUSD_WASM_WITH_EXR)
    file(GLOB TINYEXR_V3_SOURCES ../src/external/tinyexr/src/*.c)
    add_executable(lightusd_exr_wasm EXCLUDE_FROM_ALL binding-exr.c
      ../src/imageio/exr-codec.c ${TINYEXR_V3_SOURCES})
    target_include_directories(lightusd_exr_wasm PRIVATE
      ../src/external/tinyexr/include ../src/external/tinyexr/src)
    target_compile_definitions(lightusd_exr_wasm PRIVATE EXR_NO_JPH EXR_NO_ZSTD)
    set_target_properties(lightusd_exr_wasm PROPERTIES
      C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  endif()
  set(validator_sources binding-validator.cc binding-validation.cc
      ../tools/lusdchecker/lusdchecker.cc
      ../tools/lusdchecker/checker-media.cc
      ../tools/lusdchecker/checker-memory.cc ../tools/lusdchecker/checker-options.cc
      ../tools/lusdchecker/report.cc)
  if(NOT LIGHTUSD_WASM_COMPACT)
    add_lightusd_wasm_module(lightusd_validator_wasm EXCLUDE_FROM_ALL
      SOURCES ${validator_sources} $<TARGET_OBJECTS:lightusd_feature_memory>)
    target_compile_definitions(lightusd_validator_wasm PRIVATE LUSDCHECKER_MEMORY_ONLY=1)
    target_link_libraries(lightusd_validator_wasm PRIVATE lightusd_validation)
    target_include_directories(lightusd_validator_wasm PRIVATE ../src)
    target_compile_options(lightusd_validator_wasm PRIVATE -fno-exceptions -fno-rtti)

  endif()
  # Standalone Tydra render-conversion feature. It owns its own Stage and
  # RenderScene (copy-in bytes, copy-out JSON), so it needs no object sharing
  # with the core module's heap. Built with the shared module helper.
  add_lightusd_wasm_module(lightusd_tydra_wasm EXCLUDE_FROM_ALL
    SOURCES $<TARGET_OBJECTS:lightusd_wasm_bindings> ${LIGHTUSD_RENDER_BINDING_SOURCES}
      binding-tydra.cc binding-core-factory.cc binding-tydra-stream.c
      $<TARGET_OBJECTS:lightusd_feature_memory>)
  if(LIGHTUSD_WASM_COMPACT)
    target_sources(lightusd_tydra_wasm PRIVATE ${validator_sources})
    set_source_files_properties(${validator_sources} PROPERTIES COMPILE_DEFINITIONS LUSDCHECKER_MEMORY_ONLY=1)
    target_link_libraries(lightusd_tydra_wasm PRIVATE lightusd_validation)
  endif()
  target_link_libraries(lightusd_tydra_wasm PRIVATE tydra lightusd_c lightusd_core lightusd_tinyvdb)
  if(TARGET lightusd_textools)
    target_link_libraries(lightusd_tydra_wasm PRIVATE lightusd_textools)
    target_compile_definitions(lightusd_tydra_wasm PRIVATE LIGHTUSD_WITH_TEXTOOLS=1)
  endif()
  target_include_directories(lightusd_tydra_wasm PRIVATE ../src)
  target_compile_definitions(lightusd_tydra_wasm PRIVATE
    JSON_NOEXCEPTION=1 LIGHTUSD_CXX_EXCEPTIONS=0 LIGHTUSD_TYPED_BINDINGS=1)
  target_compile_options(lightusd_tydra_wasm PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions;-fno-rtti>")

  option(LIGHTUSD_WASM_LINK_MAP "Write linker maps for size attribution" OFF)
  if(LIGHTUSD_WASM_LINK_MAP)
    foreach(module core tydra validator)
      if(NOT TARGET lightusd_${module}_wasm)
        continue()
      endif()
      target_link_options(lightusd_${module}_wasm PRIVATE
        "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/${module}.map")
    endforeach()
  endif()

  # Distribution build includes optional artifacts without linking them into core.
  if(LIGHTUSD_WASM_COMPACT AND CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    add_custom_target(lightusd_core_distribution ALL
      COMMAND ${CMAKE_COMMAND} "-DDIR=${LIGHTUSD_WASM_OUTPUT_DIRECTORY}"
        "-DSUFFIX=$<$<BOOL:${LIGHTUSD_WASM64}>:_64>" "-DWITH_EXR=${LIGHTUSD_WASM_WITH_EXR}"
        -P "${PROJECT_SOURCE_DIR}/cmake/CheckCompactSize.cmake"
      DEPENDS lightusd_tydra_wasm VERBATIM)
  else()
    add_custom_target(lightusd_core_distribution ALL DEPENDS lightusd_tydra_wasm)
  endif()
  if(NOT LIGHTUSD_WASM_COMPACT)
    add_dependencies(lightusd_core_distribution lightusd_core_wasm lightusd_validator_wasm)
  endif()
  if(TARGET lightusd_exr_wasm)
    add_dependencies(lightusd_core_distribution lightusd_exr_wasm)
  endif()

  add_executable(lightusd_geometry_wasm EXCLUDE_FROM_ALL
    binding-geometry.cc meshopt-wasm.cc binding-feature.c
    $<TARGET_OBJECTS:lightusd_subdiv_objects>
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/allocator.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/clusterizer.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/indexanalyzer.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/indexcodec.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/indexgenerator.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/overdrawoptimizer.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/partition.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/quantization.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/rasterizer.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/simplifier.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/spatialorder.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/stripifier.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vcacheoptimizer.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vertexcodec.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vertexfilter.cpp
    ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vfetchoptimizer.cpp)
  if(LIGHTUSD_WITH_XATLAS)
    target_sources(lightusd_geometry_wasm PRIVATE binding-xatlas.cc
      ${PROJECT_SOURCE_DIR}/../src/external/xatlas/xatlas.cpp)
    set_source_files_properties(${PROJECT_SOURCE_DIR}/../src/external/xatlas/xatlas.cpp
      PROPERTIES COMPILE_DEFINITIONS "XA_MULTITHREADED=0")
  endif()
  add_executable(lightusd_raytrace_wasm EXCLUDE_FROM_ALL
    lightrt-wasm.cc binding-feature.c
    ../src/external/lightrt/lightrt_c.c ../src/external/lightrt/lightrt_c_tri.c)
  foreach(feature geometry raytrace)
    target_include_directories(lightusd_${feature}_wasm PRIVATE ../src)
    target_compile_definitions(lightusd_${feature}_wasm PRIVATE LIGHTUSD_TYPED_BINDINGS=1)
    target_compile_options(lightusd_${feature}_wasm PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions> $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    add_dependencies(lightusd_core_distribution lightusd_${feature}_wasm)
  endforeach()
  if(NOT LIGHTUSD_WASM_COMPACT)
    target_link_libraries(lightusd_core_wasm PRIVATE
      lightusd_urdf lightusd_c lightusd_core lightusd_tinyvdb)
    target_sources(lightusd_core_wasm PRIVATE $<TARGET_OBJECTS:lightusd_subdiv_objects>)
    if(TARGET lightusd_textools)
      target_link_libraries(lightusd_core_wasm PRIVATE lightusd_textools)
      target_compile_definitions(lightusd_core_wasm PRIVATE LIGHTUSD_WITH_TEXTOOLS=1)
    endif()
    target_include_directories(lightusd_core_wasm PRIVATE "${PROJECT_SOURCE_DIR}/../src/")
    target_compile_features(lightusd_core_wasm PRIVATE cxx_std_17)
    set_property(TARGET lightusd_core_wasm APPEND PROPERTY LINK_DEPENDS
      "${PROJECT_SOURCE_DIR}/feature-runtime.js"
      "${PROJECT_SOURCE_DIR}/core-api.js"
      "${PROJECT_SOURCE_DIR}/render-delegate.js"
      "${PROJECT_SOURCE_DIR}/image-api.js")
    target_compile_options(lightusd_core_wasm
                           PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
    target_compile_definitions(lightusd_core_wasm
                               PRIVATE JSON_NOEXCEPTION=1
                                       LIGHTUSD_CXX_EXCEPTIONS=0
                                       LIGHTUSD_TYPED_BINDINGS=1)
    if (LIGHTUSD_WASM64)
      target_compile_definitions(lightusd_core_wasm PRIVATE LIGHTUSD_WASM_MEMORY64=1)
    endif()

  endif()
  if (LIGHTUSD_WASM_DEMODEV)
    set(OUTPUT_WASM_DIR ${PROJECT_SOURCE_DIR}/demo/node_modules/lightusd/)
  else()
    set(OUTPUT_WASM_DIR ${PROJECT_SOURCE_DIR}/js/src/lightusd/)
  endif()
  if(LIGHTUSD_WASM_OUTPUT_DIRECTORY)
    set(OUTPUT_WASM_DIR "${LIGHTUSD_WASM_OUTPUT_DIRECTORY}")
  endif()

  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(LIGHTUSD_CORE_EMCC_LINK_FLAGS "-g4 -sENVIRONMENT='web,worker,node' \
     -sMALLOC=dlmalloc \
     -sSTACK_SIZE=512000 \
     -sINITIAL_MEMORY=4194304 \
     -sALLOW_MEMORY_GROWTH=1 \
     -sMEMORY_GROWTH_GEOMETRIC_STEP=0.1 \
     -sFILESYSTEM=0 \
     -sWASM_BIGINT=1 \
     -sMODULARIZE=1 -sEXPORT_ES6 \
     -sINVOKE_RUN=0 ")
  else()
    if (CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
      set(LIGHTUSD_CORE_EMCC_LINK_OPT_FLAGS "-Oz ")
      if(LIGHTUSD_WASM_COMPACT)
        # Share similar function bodies across the linked translation units.
        # Clean up the introduced calls while preserving function locality.
        string(APPEND LIGHTUSD_CORE_EMCC_LINK_OPT_FLAGS
          "-sBINARYEN_EXTRA_PASSES=merge-similar-functions,code-folding,-Oz ")
      endif()
    else()
      set(LIGHTUSD_CORE_EMCC_LINK_OPT_FLAGS "")
    endif()
    set(LIGHTUSD_CORE_EMCC_LINK_FLAGS "${LIGHTUSD_CORE_EMCC_LINK_OPT_FLAGS}-sENVIRONMENT='web,worker,node' \
     -sMALLOC=dlmalloc \
     -sSTACK_SIZE=512000 \
     -sINITIAL_MEMORY=4194304 \
     -sALLOW_MEMORY_GROWTH=1 \
     -sMEMORY_GROWTH_GEOMETRIC_STEP=0.1 \
     -sFILESYSTEM=0 \
     -sSAFE_HEAP=0 \
     -sWASM_BIGINT=1 \
     -sMODULARIZE=1 -sEXPORT_ES6 \
     -sINVOKE_RUN=0 ")
  endif()
  if (LIGHTUSD_SIMD_FLAGS)
    string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS " ${LIGHTUSD_SIMD_FLAGS}")
  endif()
  if (LIGHTUSD_WASM64)
    string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS " -sASSERTIONS=2 -sMEMORY64 -sMAXIMUM_MEMORY=16GB")
  else()
    string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS " -sASSERTIONS=1")
  endif()
  if (LIGHTUSD_WASM_MALLOC)
    # Last -sMALLOC wins.
    string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS " -sMALLOC=${LIGHTUSD_WASM_MALLOC}")
  endif()
  string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS " -sEXPORTED_RUNTIME_METHODS=['HEAPU8']")
  # LightUSDLoader/tests hand the module a zstd-decompressed wasmBinary;
  # newer emscripten dropped wasmBinary from the default
  # INCOMING_MODULE_JS_API, so pin the default list plus wasmBinary.
  string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS " -sINCOMING_MODULE_JS_API=['ENVIRONMENT','arguments','canvas','dynamicLibraries','elementPointerLock','instantiateWasm','locateFile','monitorRunDependencies','noExitRuntime','noInitialRun','onAbort','onExit','onRuntimeInitialized','postRun','preInit','preRun','print','printErr','setStatus','statusMessage','stderr','stdin','stdout','thisProgram','wasm','wasmBinary','websocket']")
  string(APPEND LIGHTUSD_CORE_EMCC_LINK_FLAGS
    " --post-js \"${PROJECT_SOURCE_DIR}/feature-runtime.js\" --post-js \"${PROJECT_SOURCE_DIR}/core-api.js\" --post-js \"${PROJECT_SOURCE_DIR}/render-delegate.js\" --post-js \"${PROJECT_SOURCE_DIR}/image-api.js\"")

  # Independently linked features replace the core-only APIs with their own
  # post-JS bridge. Derive their flags once so a later API split cannot leave
  # a core-only file behind and break every feature module.
  set(LIGHTUSD_FEATURE_EMCC_LINK_FLAGS "${LIGHTUSD_CORE_EMCC_LINK_FLAGS}")
  foreach(core_only_api core-api render-api render-api-core render-delegate image-api)
    string(REPLACE " --post-js \"${PROJECT_SOURCE_DIR}/${core_only_api}.js\"" ""
      LIGHTUSD_FEATURE_EMCC_LINK_FLAGS "${LIGHTUSD_FEATURE_EMCC_LINK_FLAGS}")
  endforeach()

  if(NOT LIGHTUSD_WASM_COMPACT)
    set_target_properties(
        lightusd_core_wasm
        PROPERTIES OUTPUT_NAME ${BUILD_TARGET}
                   SUFFIX ".js"
                   RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR}
                   LINK_FLAGS "${LIGHTUSD_CORE_EMCC_LINK_FLAGS}")
  endif()
  foreach(feature geometry raytrace)
    set(feature_output lightusd_${feature})
    if(LIGHTUSD_WASM64)
      string(APPEND feature_output "_64")
    endif()
    set(feature_flags "${LIGHTUSD_FEATURE_EMCC_LINK_FLAGS}")
    string(APPEND feature_flags " --post-js \"${PROJECT_SOURCE_DIR}/${feature}-api.js\"")
    set_target_properties(lightusd_${feature}_wasm PROPERTIES OUTPUT_NAME ${feature_output}
      SUFFIX ".js" RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR} LINK_FLAGS "${feature_flags}")
    set_property(TARGET lightusd_${feature}_wasm APPEND PROPERTY LINK_DEPENDS
      "${PROJECT_SOURCE_DIR}/feature-runtime.js" "${PROJECT_SOURCE_DIR}/${feature}-api.js")
  endforeach()
  foreach(feature validator exr)
    if(TARGET lightusd_${feature}_wasm)
      target_sources(lightusd_${feature}_wasm PRIVATE binding-feature.c)
      target_include_directories(lightusd_${feature}_wasm PRIVATE ../src)
    endif()
  endforeach()
  set(VALIDATOR_OUTPUT lightusd_validator)
  if(LIGHTUSD_WASM64)
    string(APPEND VALIDATOR_OUTPUT "_64")
  endif()
  if(NOT LIGHTUSD_WASM_COMPACT)
    # Independent memory and exports: no dynamic-linking retention in scene core.
    set(VALIDATOR_LINK_FLAGS "${LIGHTUSD_FEATURE_EMCC_LINK_FLAGS}")
    string(APPEND VALIDATOR_LINK_FLAGS " --post-js \"${PROJECT_SOURCE_DIR}/validator-api.js\"")
    set_target_properties(lightusd_validator_wasm PROPERTIES
      OUTPUT_NAME ${VALIDATOR_OUTPUT} SUFFIX ".js"
      RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR}
      LINK_FLAGS "${VALIDATOR_LINK_FLAGS}")
    set_property(TARGET lightusd_validator_wasm APPEND PROPERTY LINK_DEPENDS
      "${PROJECT_SOURCE_DIR}/validator-api.js")
  endif()
  set(TYDRA_OUTPUT lightusd_tydra)
  if(LIGHTUSD_WASM64)
    string(APPEND TYDRA_OUTPUT "_64")
  endif()
  if(LIGHTUSD_WASM_COMPACT)
    include(cmake/CompactRuntime.cmake)
  else()
    set(TYDRA_LINK_FLAGS "${LIGHTUSD_CORE_EMCC_LINK_FLAGS}")
    # Core's delegate must not run inside the feature (it would load itself).
    string(REPLACE " --post-js \"${PROJECT_SOURCE_DIR}/render-delegate.js\"" ""
      TYDRA_LINK_FLAGS "${TYDRA_LINK_FLAGS}")
    string(APPEND TYDRA_LINK_FLAGS
      " --post-js \"${PROJECT_SOURCE_DIR}/render-api.js\" --post-js \"${PROJECT_SOURCE_DIR}/render-api-core.js\" --post-js \"${PROJECT_SOURCE_DIR}/tydra-api.js\"")
  endif()
  set_target_properties(lightusd_tydra_wasm PROPERTIES
    OUTPUT_NAME ${TYDRA_OUTPUT} SUFFIX ".js"
    RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR}
    LINK_FLAGS "${TYDRA_LINK_FLAGS}")
  set_property(TARGET lightusd_tydra_wasm APPEND PROPERTY LINK_DEPENDS
    "${PROJECT_SOURCE_DIR}/feature-runtime.js" "${PROJECT_SOURCE_DIR}/core-api.js"
    "${PROJECT_SOURCE_DIR}/render-api.js" "${PROJECT_SOURCE_DIR}/render-api-core.js"
    "${PROJECT_SOURCE_DIR}/image-api.js" "${PROJECT_SOURCE_DIR}/tydra-api.js")
  if(TARGET lightusd_exr_wasm)
    string(REPLACE "validator" "exr" EXR_OUTPUT "${VALIDATOR_OUTPUT}")
    set(EXR_LINK_FLAGS "${LIGHTUSD_FEATURE_EMCC_LINK_FLAGS}")
    string(APPEND EXR_LINK_FLAGS " --post-js \"${PROJECT_SOURCE_DIR}/exr-api.js\"")
    set_target_properties(lightusd_exr_wasm PROPERTIES
      OUTPUT_NAME ${EXR_OUTPUT} SUFFIX ".js"
      RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR} LINK_FLAGS "${EXR_LINK_FLAGS}")
    set_property(TARGET lightusd_exr_wasm APPEND PROPERTY LINK_DEPENDS
      "${PROJECT_SOURCE_DIR}/exr-api.js")
  endif()
  return()
endif()

# [lightusd]
add_subdirectory(../  lightusd)

list(
  APPEND
  SOURCES
  binding-legacy.cc
  lightrt-wasm.cc
  meshopt-wasm.cc
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/allocator.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/clusterizer.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/indexanalyzer.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/indexcodec.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/indexgenerator.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/overdrawoptimizer.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/partition.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/quantization.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/rasterizer.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/simplifier.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/spatialorder.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/stripifier.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vcacheoptimizer.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vertexcodec.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vertexfilter.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/meshoptimizer/vfetchoptimizer.cpp
  ${PROJECT_SOURCE_DIR}/../src/external/lightrt/lightrt_c.c
  ${PROJECT_SOURCE_DIR}/../src/external/lightrt/lightrt_c_tri.c
)
if (LIGHTUSD_WITH_XATLAS)
  list(APPEND SOURCES ${PROJECT_SOURCE_DIR}/../src/external/xatlas/xatlas.cpp)
  # xatlas has an internal task scheduler, but the default WASM product does
  # not enable Emscripten pthreads/SharedArrayBuffer. Keep the worker boundary
  # at the JS level and compile the library's scheduler deterministically.
  set_source_files_properties(
    ${PROJECT_SOURCE_DIR}/../src/external/xatlas/xatlas.cpp
    PROPERTIES COMPILE_DEFINITIONS "XA_MULTITHREADED=0")
  add_compile_definitions(LIGHTUSD_WITH_XATLAS=1)
endif()
# The legacy product deliberately excludes core bindings.


add_executable(${BUILD_TARGET} ${SOURCES})
add_sanitizers(${BUILD_TARGET})

target_compile_options(${BUILD_TARGET} PRIVATE ${EXT_COMPILE_OPTIONS})
target_compile_options(${BUILD_TARGET}
                       PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
                               $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
target_compile_definitions(${BUILD_TARGET}
                           PRIVATE JSON_NOEXCEPTION=1
                                   LIGHTUSD_CXX_EXCEPTIONS=0
                                   LIGHTUSD_CXX_RTTI=0
                                   EMSCRIPTEN_HAS_UNBOUND_TYPE_NAMES=0)
if (LIGHTUSD_WASM64)
  target_compile_definitions(${BUILD_TARGET} PRIVATE LIGHTUSD_WASM_MEMORY64=1)
endif()

# Pass through compile definitions for feature flags
target_sources(${BUILD_TARGET} PRIVATE binding-udim.cc)

if (LIGHTUSD_WITH_EXR)
  target_compile_definitions(${BUILD_TARGET} PRIVATE LIGHTUSD_WITH_EXR=1)
endif()

# C++20 coroutine support belongs to the legacy async binding.
if (LIGHTUSD_WASM_PRODUCT STREQUAL "legacy" AND LIGHTUSD_WASM_COROUTINE)
  message(STATUS "LightUSD WASM: C++20 coroutine async loading enabled")
  target_compile_definitions(${BUILD_TARGET} PRIVATE LIGHTUSD_USE_COROUTINE=1)
endif()

# lightusd dir. Legacy-only headers live in src/legacy/ and must win over
# same-named shared paths, as in the root legacy build.
target_include_directories(${BUILD_TARGET} BEFORE
                           PRIVATE "${PROJECT_SOURCE_DIR}/../src/legacy")
# Legacy code lives in lightusd::legacy (see src/legacy/legacy-namespace.hh).
target_compile_options(${BUILD_TARGET} PRIVATE
  "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${PROJECT_SOURCE_DIR}/../src/legacy/legacy-namespace.hh>")
target_include_directories(${BUILD_TARGET}
                           PRIVATE "${PROJECT_SOURCE_DIR}/../src/")


target_link_libraries(${BUILD_TARGET} PRIVATE lightusd::legacy_static
                                              ${EXT_LIBRARIES} PUBLIC ${CMAKE_DL_LIBS})

# The main WASM module exposes the same Basis-free `uni` scene-texture path as
# the standalone texcomp demo. Referencing textools directly keeps its public
# headers visible to binding-legacy.cc and prevents the transcoders from being stripped.
if (LIGHTUSD_WITH_TEXTOOLS)
  target_compile_definitions(${BUILD_TARGET} PRIVATE LIGHTUSD_WITH_TEXTOOLS=1)
  target_link_libraries(${BUILD_TARGET} PRIVATE lightusd_textools)
endif()

source_group("Source Files" FILES ${SOURCES})

if (EMSCRIPTEN)

    if (LIGHTUSD_WASM_DEMODEV)
      set(OUTPUT_WASM_DIR ${PROJECT_SOURCE_DIR}/demo/node_modules/lightusd/)
    else()
      set(OUTPUT_WASM_DIR ${PROJECT_SOURCE_DIR}/js/src/lightusd/)
    endif()
    if(LIGHTUSD_WASM_OUTPUT_DIRECTORY)
      set(OUTPUT_WASM_DIR "${LIGHTUSD_WASM_OUTPUT_DIRECTORY}")
    endif()

    set_target_properties(
        ${BUILD_TARGET}
        PROPERTIES OUTPUT_NAME ${BUILD_TARGET}
                   SUFFIX ".js"
                   RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_WASM_DIR})
    #set(CMAKE_EXECUTABLE_SUFFIX ".html")
endif()


# for debugging
# --memoryprofiler
# --source-map-base http://localhost:8021/

# flags = try to lower heap memory use

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
  if (LIGHTUSD_WASM_DEBUG)
    # Enhanced debug mode with source maps, stack traces, and runtime checks
    set(LIGHTUSD_EMCC_LINK_FLAGS "-g -gsource-map -sENVIRONMENT='web,worker,node' \
     -sMALLOC=emmalloc \
     -sSTACK_SIZE=1024000 \
     -sALLOW_MEMORY_GROWTH=1 \
     -sFILESYSTEM=0 \
     -sSAFE_HEAP=1 \
     -sSTACK_OVERFLOW_CHECK=2 \
     -sASSERTIONS=2 \
     -sWASM_BIGINT=1 \
     -sMODULARIZE=1 -sEXPORT_ES6 \
     -sINVOKE_RUN=0 --bind \
     --source-map-base http://localhost:5173/ ")
  else()
    # Standard debug mode
    set(LIGHTUSD_EMCC_LINK_FLAGS "-g4 -sENVIRONMENT='web,worker,node' \
     -sMALLOC=emmalloc \
     -sSTACK_SIZE=1024000 \
     -sALLOW_MEMORY_GROWTH=1 \
     -sFILESYSTEM=0 \
     -sSAFE_HEAP=1 \
     -sWASM_BIGINT=1 \
     -sMODULARIZE=1 -sEXPORT_ES6 \
     -sINVOKE_RUN=0 --bind \
     --source-map-base http://localhost:5173/ ")
  endif()
else()
  if (CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    set(LIGHTUSD_EMCC_LINK_OPT_FLAGS "-Oz ")
  else()
    set(LIGHTUSD_EMCC_LINK_OPT_FLAGS "")
  endif()

  set(LIGHTUSD_EMCC_LINK_FLAGS "${LIGHTUSD_EMCC_LINK_OPT_FLAGS}-sENVIRONMENT='web,worker,node' \
   -sMALLOC=emmalloc \
   -sSTACK_SIZE=512000 \
   -sALLOW_MEMORY_GROWTH=1 \
   -sFILESYSTEM=0 \
   -sSAFE_HEAP=0 \
   -sWASM_BIGINT=1 \
   -sMODULARIZE=1 -sEXPORT_ES6 \
   -sINVOKE_RUN=0 --bind ")
endif()

if (LIGHTUSD_SIMD_FLAGS)
  string(APPEND LIGHTUSD_EMCC_LINK_FLAGS " ${LIGHTUSD_SIMD_FLAGS}")
endif()

if (LIGHTUSD_WASM64)
  # assertion=1 cause runtime error(Cannot mix BigInt and ... in assert()), so use 2
  # MAXIMUM_MEMORY=16GB: only reserves address space (ALLOW_MEMORY_GROWTH grows
  # on demand); the in-heap folder flatten of a multi-GB UE-export scene (e.g.
  # a 2.5 GB source folder) needs ~10 GB.
  # MALLOC=dlmalloc: emmalloc asserts (debug_region_is_consistent in
  # emmalloc_free) once the wasm64 heap grows past ~8 GB; dlmalloc handles the
  # large-heap case. (The later -sMALLOC overrides the emmalloc set in the
  # common flags above.)
  string(APPEND LIGHTUSD_EMCC_LINK_FLAGS " -sASSERTIONS=2 -sMEMORY64 -sMAXIMUM_MEMORY=16GB -sMALLOC=dlmalloc")
else()
  string(APPEND LIGHTUSD_EMCC_LINK_FLAGS " -sASSERTIONS=1 ")
endif()

# Export heap views for zero-copy streaming and typed pointer descriptors used
# by the web loader fast path.
string(APPEND LIGHTUSD_EMCC_LINK_FLAGS " -sEXPORTED_RUNTIME_METHODS=['HEAPU8','HEAP8','HEAP16','HEAPU32','HEAPF32']")
# Allow callers to supply an explicit wasmBinary.
string(APPEND LIGHTUSD_EMCC_LINK_FLAGS " -sINCOMING_MODULE_JS_API=['ENVIRONMENT','arguments','canvas','dynamicLibraries','elementPointerLock','instantiateWasm','locateFile','monitorRunDependencies','noExitRuntime','noInitialRun','onAbort','onExit','onRuntimeInitialized','postRun','preInit','preRun','print','printErr','setStatus','statusMessage','stderr','stdin','stdout','thisProgram','wasm','wasmBinary','websocket']")

message(STATUS ${LIGHTUSD_EMCC_LINK_FLAGS})

set_target_properties(${BUILD_TARGET} PROPERTIES LINK_FLAGS "${LIGHTUSD_EMCC_LINK_FLAGS}")

# ENVIRONMENT=web
# SINGLE_FILE=1
