cmake_minimum_required(VERSION 3.16)

# Re-enter this source directory in a separate binary directory for legacy.
# This preserves its root-relative source lists while isolating its directory
# compile definitions, include paths, and namespace bridge from core targets.
if(_LIGHTUSD_CONFIGURE_LEGACY_PRODUCT)
  include(${CMAKE_CURRENT_LIST_DIR}/src/legacy/legacy.cmake)
  return()
endif()

project(lightusd C CXX)

# Sources are UTF-8. Without /utf-8, MSVC reads them in the system code page
# (e.g. CP932 on Japanese Windows): C4819 warnings, and a multibyte character at
# the end of a comment can swallow the following line.
if(MSVC)
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
endif()

# Clang 21+ / AppleClang tightens -Wthread-safety-negative under -Weverything.
# Detect it once for the whole tree: the legacy product re-enters this file
# separately, but core-only builds (the default) never run that detection and
# would otherwise build lusdview/lusdrender with -Werror and fail on annotated
# std::mutex headers.
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-Wthread-safety-negative"
                        LIGHTUSD_HAS_WTHREAD_SAFETY_NEGATIVE)

# A POSIX bash for shell-driven tests. On Windows, C:\Windows\System32ash.exe
# is the WSL launcher (cannot read D:/... paths), so prefer Git for Windows' bash.
if(WIN32)
  find_program(LIGHTUSD_BASH NAMES bash
               HINTS "$ENV{ProgramFiles}/Git/bin" "$ENV{ProgramFiles}/Git/usr/bin"
               NO_DEFAULT_PATH)
endif()
find_program(LIGHTUSD_BASH NAMES bash)
set(LUSDR_BASH "${LIGHTUSD_BASH}" CACHE FILEPATH "bash for lusdrender tests" FORCE)
# Command prefix for running scripts. Git bash rewrites POSIX-looking arguments
# such as "/World/Camera" into Windows paths unless excluded.
if(WIN32)
  # Prim/camera paths the scripts pass to the renderers; real file paths
  # (/d/work/...) must still be converted.
  set(_lusd_excl "/C$<SEMICOLON>/Cam$<SEMICOLON>/Camera$<SEMICOLON>/World$<SEMICOLON>/root$<SEMICOLON>/Render$<SEMICOLON>/P$<SEMICOLON>/NotSelected")
  set(LIGHTUSD_BASH_CMD ${CMAKE_COMMAND} -E env "MSYS2_ARG_CONV_EXCL=${_lusd_excl}" PYTHONUTF8=1 "${LIGHTUSD_BASH}")
else()
  set(LIGHTUSD_BASH_CMD "${LIGHTUSD_BASH}")
endif()
option(LIGHTUSD_NATIVE_IO "Enable built-in native filesystem I/O backends" ON)
if(NOT LIGHTUSD_NATIVE_IO)
  add_definitions(-DLIGHTUSD_NO_NATIVE_IO=1 -DLIGHTUSD_NO_MMAP=1 -DLIGHTUSD_NO_NATIVE_RESOLVER_IO=1 -DLIGHTUSD_MMAP_SUPPORTED=0)
endif()
option(LIGHTUSD_NATIVE_HOST_SERVICES "Build the explicit native host service provider" ON)

include(${PROJECT_SOURCE_DIR}/tools/ousddiff/tests.cmake)

# PROJECT_IS_TOP_LEVEL is available from cmake 3.21
if (CMAKE_VERSION VERSION_LESS 3.21)
  if ("${CMAKE_PROJECT_NAME}" STREQUAL "lightusd")
    set(PROJECT_IS_TOP_LEVEL ON)
  endif()
endif ()

# Default to Release when configured as the top-level project and no build
# type was given. Without this, single-config generators (Make/Ninja) leave
# CMAKE_BUILD_TYPE empty, which on GCC/Clang means -O0 and silently produces
# binaries that are 2-3x slower than expected (observed: lusdcat parsing
# went from 3.8s -> 1.3s after switching from the empty default to Release).
if (PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "LightUSD: CMAKE_BUILD_TYPE not set; defaulting to Release.")
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING
      "Build type (Debug|Release|RelWithDebInfo|MinSizeRel)" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
      "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif ()


# The core implementation (src/) is always built. The legacy implementation
# (src/legacy) is compiled on request only and is not tested.
option(LIGHTUSD_BUILD_LEGACY
       "Also build the legacy implementation (src/legacy; compiled, not tested)" OFF)
# [ccache] Configured first so the core and the legacy build use it.
option(LIGHTUSD_USE_CCACHE "Use ccache for faster recompile." ON)
option(LIGHTUSD_LEGACY_USE_PCH "Legacy: use a precompiled header (does not help that codebase; opt-in)." OFF)
if(LIGHTUSD_USE_CCACHE)
  if(MSVC)
    # No ccache support
  else()
    find_program(CCACHE_EXE ccache)
    if(CCACHE_EXE)

      message(STATUS "Use ccache : " ${CCACHE_EXE})

      # ccache + precompiled headers: ccache will refuse to cache PCH-using TUs
      # unless told to relax the PCH/time-macro hash checks. Wrap the launcher
      # with `env CCACHE_SLOPPINESS=...` (Unix; MSVC path does not use ccache).
      set(CCACHE_LAUNCHER "${CCACHE_EXE}")
      if((LIGHTUSD_USE_PCH OR LIGHTUSD_LEGACY_USE_PCH OR NOT DEFINED LIGHTUSD_USE_PCH) AND CMAKE_HOST_UNIX)
        set(CCACHE_LAUNCHER env CCACHE_SLOPPINESS=pch_defines,time_macros "${CCACHE_EXE}")
      endif()

      # CMAKE_C_COMPILER_LAUNCHER = available from cmake 3.4+)
      if(CMAKE_C_COMPILER_LAUNCHER)
        set(CMAKE_C_COMPILER_LAUNCHER "${CMAKE_C_COMPILER_LAUNCHER}"
                                      ${CCACHE_LAUNCHER})
      else()
        set(CMAKE_C_COMPILER_LAUNCHER ${CCACHE_LAUNCHER})
      endif()

      if(CMAKE_CXX_COMPILER_LAUNCHER)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${CMAKE_CXX_COMPILER_LAUNCHER}"
                                        ${CCACHE_LAUNCHER})
      else()
        set(CMAKE_CXX_COMPILER_LAUNCHER ${CCACHE_LAUNCHER})
      endif()

    endif(CCACHE_EXE)
  endif()
endif()

# ---- Core -----------------------------------------------------------------
# Sanitizer support (SANITIZE_ADDRESS / SANITIZE_UNDEFINED) for core targets.
list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake/sanitizers)
find_package(Sanitizers)
if(SANITIZE_ADDRESS)
  set(CMAKE_EXE_LINKER_FLAGS
      "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address -fno-omit-frame-pointer")
endif()
if(SANITIZE_UNDEFINED)
  set(CMAKE_EXE_LINKER_FLAGS
      "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=undefined")
endif()
# add_sanitizers() covers only the targets that call it. That is not enough for
# ThreadSanitizer: it misses races in the other libraries, and reports false
# ones when their synchronization is not instrumented.
option(SANITIZE_WHOLE_PROGRAM
       "Instrument every target, vendored C included (always on with SANITIZE_THREAD)"
       OFF)
if((SANITIZE_THREAD OR SANITIZE_WHOLE_PROGRAM) AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  include(${PROJECT_SOURCE_DIR}/cmake/sanitizers/whole-program.cmake)
endif()
option(LIGHTUSD_BUILD_TESTS "Build tests" OFF)
option(LIGHTUSD_BUILD_EXAMPLES "Build examples" OFF)
if(NOT DEFINED LIGHTUSD_BUILD_LUSDCAT)
  # `lusdcat` is the default CLI. WASM/WASI builds have no command line to
  # drive, so they skip it.
  if(EMSCRIPTEN OR WASI OR CMAKE_SYSTEM_NAME STREQUAL "WASI")
    set(LIGHTUSD_BUILD_LUSDCAT OFF CACHE BOOL "Build the lusdcat CLI")
  else()
    set(LIGHTUSD_BUILD_LUSDCAT ON CACHE BOOL "Build the lusdcat CLI")
  endif()
endif()
if(NOT DEFINED LIGHTUSD_ENABLE_THREAD)
  # Parallel paths (source warm, arc-layer prefetch, opinion fill,
  # crate-writer build) are ON by default for native builds; WASM keeps
  # std::thread off.
  if(EMSCRIPTEN)
    set(LIGHTUSD_ENABLE_THREAD OFF CACHE BOOL "Enable optional parallel paths")
  else()
    set(LIGHTUSD_ENABLE_THREAD ON CACHE BOOL "Enable optional parallel paths")
  endif()
endif()
if(LIGHTUSD_BUILD_EXAMPLES AND NOT DEFINED LIGHTUSD_BUILD_C_API_EXAMPLE)
  set(LIGHTUSD_BUILD_C_API_EXAMPLE ON CACHE BOOL
      "Build the public C API consumer example")
endif()
if(LIGHTUSD_BUILD_TESTS)
# Many tests hard-code "/tmp/..." scratch paths, which Windows resolves to
# <current drive>:/tmp. Make sure that directory exists.
if(WIN32)
  string(REGEX MATCH "^[A-Za-z]:/" _lusd_drive_root "${CMAKE_BINARY_DIR}")
  if(_lusd_drive_root)
    file(MAKE_DIRECTORY "${_lusd_drive_root}tmp")
  endif()
endif()
  enable_testing()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME core_migration_names
      COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check-core-migration.py)
    set_tests_properties(core_migration_names PROPERTIES LABELS "core;migration")
  endif()
endif()
add_subdirectory(src)
if(COMMAND add_sanitizers)
  add_sanitizers(lightusd_core)
endif()
add_library(lightusd::core ALIAS lightusd_core)

# The MaterialX mip evaluator regression is CPU-only and must remain available
# in headless builds that do not configure the GUI viewer.
if(LIGHTUSD_BUILD_TESTS)
  set(LIGHTUSD_MTLX_RENDER_DIR
      ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender)
  add_executable(mtlx_mip_evaluator_test
    examples/lusdview/tests/lightrt_mtlx_mip_test.c
    ${LIGHTUSD_MTLX_RENDER_DIR}/color.c
    ${LIGHTUSD_MTLX_RENDER_DIR}/mtlx_doc.c
    ${LIGHTUSD_MTLX_RENDER_DIR}/mtlx_eval.c
    ${LIGHTUSD_MTLX_RENDER_DIR}/mtlx_xml.c
    ${LIGHTUSD_MTLX_RENDER_DIR}/texture.c
    ${LIGHTUSD_MTLX_RENDER_DIR}/third_party_impl.c)
  target_compile_features(mtlx_mip_evaluator_test PRIVATE c_std_11)
  target_include_directories(mtlx_mip_evaluator_test PRIVATE
    ${LIGHTUSD_MTLX_RENDER_DIR} ${PROJECT_SOURCE_DIR}/src/external)
  if(UNIX AND NOT APPLE)
    target_link_libraries(mtlx_mip_evaluator_test PRIVATE m)
  endif()
  add_test(NAME mtlx_mip_evaluator_test COMMAND mtlx_mip_evaluator_test)
  set_tests_properties(mtlx_mip_evaluator_test PROPERTIES LABELS "core;materialx")
endif()

# Default external USD asset corpus for regression tests.  The repository-local
# symlink is intentionally the default so a checkout with `usd-assets` present
# exercises the asset gates without machine-specific paths; callers can point
# this at another corpus with -DLIGHTUSD_USD_ASSETS_ROOT=... .
set(_lightusd_default_usd_assets_root "${PROJECT_SOURCE_DIR}/usd-assets")
if(IS_DIRECTORY "${_lightusd_default_usd_assets_root}")
  get_filename_component(_lightusd_default_usd_assets_root
                         "${_lightusd_default_usd_assets_root}" REALPATH)
endif()
set(LIGHTUSD_USD_ASSETS_ROOT "${_lightusd_default_usd_assets_root}" CACHE PATH
    "Root directory for lusdview/lusdrender USD asset regressions")
unset(_lightusd_default_usd_assets_root)
option(LIGHTUSD_LUSDVIEW_NVIDIA_OFFLOAD
       "Apply NVIDIA PRIME/GLVND offload variables to lusdview CTest cases when the NVIDIA device is visible"
       OFF)
option(LIGHTUSD_BUILD_TOOLS "Build command-line tools (lusdchecker, ...)" OFF)
option(LIGHTUSD_BUILD_QUICKLOOK
       "Build the minimal portable USD Quick Look viewer 'lusdquicklook'."
       OFF)
option(LUSDQUICKLOOK_WITH_VULKAN
       "Enable the shared offscreen Vulkan backend when lusdview is built" ON)
option(LIGHTUSD_BUILD_GUI_VIEWER
       "Build the interactive GUI USD viewer example 'lusdview' (requires OpenGL/GLFW; Vulkan optional). Pulls in window-system deps; keep OFF for headless CI."
       OFF)
if(NOT TARGET lightusd_render_material AND LIGHTUSD_WITH_TYDRA AND
   (LIGHTUSD_BUILD_GUI_VIEWER OR LIGHTUSD_BUILD_TOOLS OR LIGHTUSD_BUILD_QUICKLOOK))
  add_subdirectory(examples/common/render-material)
endif()
# lusdview defines the full shared GPU-RT library, so it precedes lusdrender
# (which adds a GUI-free variant only when lusdview is absent).
if(LIGHTUSD_BUILD_GUI_VIEWER AND LIGHTUSD_WITH_TYDRA)
  if(APPLE)
    enable_language(OBJC OBJCXX)
  endif()
  add_subdirectory(examples/lusdview)
endif()
if(LIGHTUSD_BUILD_TOOLS)
  add_subdirectory(tools/lusdchecker)
  add_subdirectory(tools/lusddeps)
  if(LIGHTUSD_WITH_USDPDB)
    add_subdirectory(tools/lusdpdb)
  endif()
  add_subdirectory(tools/lusddumpcrate)
  add_subdirectory(tools/lusddiff)
  add_subdirectory(tools/lusdzconvert)
  if(LIGHTUSD_WITH_TYDRA AND NOT TARGET lusdrender)
    add_subdirectory(tools/lusdrender)
  endif()
endif()
if(LIGHTUSD_BUILD_EXAMPLES)
  add_subdirectory(examples/save_usda)
  add_subdirectory(examples/api_tutorial)
  add_subdirectory(examples/file_format)
  if(TARGET lightusd_c)
    add_subdirectory(examples/c_api_example)
  endif()
endif()

if(LIGHTUSD_BUILD_EXAMPLES AND LIGHTUSD_WITH_TYDRA)
  add_subdirectory(examples/workflows)
  add_subdirectory(examples/tydra_to_renderscene)
endif()

option(LIGHTUSD_BUILD_TEXTURE_GPU_BENCH
       "Build the standalone headless Vulkan/CUDA/HIP texture benchmark" OFF)
if(LIGHTUSD_BUILD_TEXTURE_GPU_BENCH)
  if(NOT TARGET lightusd_preview_images OR NOT TARGET lightusd_textools)
    message(FATAL_ERROR "Texture benchmark requires LIGHTUSD_WITH_TYDRA=ON and LIGHTUSD_WITH_TEXTOOLS=ON")
  endif()
  add_subdirectory(tools/lusdview-texture-bench)
endif()

# Scene overlays use core records and can be checked without a GUI/GPU build.
if(LIGHTUSD_BUILD_TESTS AND LIGHTUSD_WITH_TYDRA)
  add_executable(lusdview_scene_gizmos_test
    examples/lusdview/tests/scene_gizmos_test.cc)
  target_compile_features(lusdview_scene_gizmos_test PRIVATE cxx_std_17)
  target_include_directories(lusdview_scene_gizmos_test PRIVATE
    ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/examples/common
    ${PROJECT_SOURCE_DIR}/examples/lusdview)
  add_executable(lusdview_physics_preview_test
    examples/lusdview/tests/physics_preview_test.cc
    examples/lusdview/physics_preview.cc
    examples/lusdview/public_stage_queries.cc)
  target_compile_features(lusdview_physics_preview_test PRIVATE cxx_std_17)
  target_include_directories(lusdview_physics_preview_test PRIVATE
    ${PROJECT_SOURCE_DIR}/examples/lusdview)
  target_link_libraries(lusdview_physics_preview_test PRIVATE lightusd_c lightusd_render_c lightusd_rb_solver)
  add_test(NAME lusdview_physics_preview_test COMMAND lusdview_physics_preview_test)
  add_test(NAME lusdview_scene_gizmos_test COMMAND lusdview_scene_gizmos_test)
  set_tests_properties(lusdview_scene_gizmos_test lusdview_physics_preview_test PROPERTIES LABELS "lusdview;core")
endif()

# End-to-end workflow over the core CLI tools.
if(LIGHTUSD_BUILD_TESTS AND TARGET lusddeps AND TARGET quickstart AND TARGET lusddiff)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    set(workflow_capture_args)
    if(TARGET lusdrender)
      list(APPEND workflow_capture_args --capture-renderer $<TARGET_FILE:lusdrender>)
    endif()
    add_test(NAME workflow_tools COMMAND ${Python3_EXECUTABLE}
      ${PROJECT_SOURCE_DIR}/tests/run-workflow-tools.py --bin-dir ${CMAKE_BINARY_DIR} ${workflow_capture_args})
    set_tests_properties(workflow_tools PROPERTIES TIMEOUT 120 LABELS "tools;core")
  endif()
endif()

# End-to-end OpenPBR white-furnace set: usdrecord + usdview + lusdrender CPU and
# Vulkan raster. Skips (77) when the OpenUSD installs or a usable GPU are absent.
if(LIGHTUSD_BUILD_TESTS AND TARGET lusdrender AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    # lusdrender only gains --vk-raster when lusdview's Vulkan preview is built.
    set(furnace_backend_args)
    if(NOT TARGET lightusd_vulkan_preview)
      set(furnace_backend_args --lightusd-backends cpu)
    endif()
    add_test(NAME tool-render-compare-openpbr-furnace
      COMMAND ${LIGHTUSD_BASH_CMD}
              ${PROJECT_SOURCE_DIR}/tests/feat/openpbr-furnace/run-batch.sh
              --lusdrender $<TARGET_FILE:lusdrender>
              --suite core --ctest --openusd-profiles dev
              --artifacts ${CMAKE_BINARY_DIR}/render-compare-openpbr-furnace
              ${furnace_backend_args})
    set_tests_properties(tool-render-compare-openpbr-furnace PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 3600
      RESOURCE_LOCK lusdview_semantic_gpu
      LABELS "tools;render-compare;materialx;openpbr;furnace")
    # usdrecord (Storm) vs lusdrender -usdrecordLook: colour, depth, Neye and
    # primId on generated scenes. Needs an OpenUSD install whose usdrecord has
    # the --captureAov extension (LIGHTUSD_USDRECORD_AOV_ROOT); skips (77)
    # otherwise.
    add_test(NAME tool-lusdrender-usdrecord-parity
      COMMAND ${Python3_EXECUTABLE}
              ${PROJECT_SOURCE_DIR}/tools/render_compare/check_usdrecord_parity.py
              --lusdrender $<TARGET_FILE:lusdrender>
              --out ${CMAKE_BINARY_DIR}/usdrecord-parity
              --limits ${PROJECT_SOURCE_DIR}/tests/feat/usdrecord-parity/limits.json
              --ctest)
    set_tests_properties(tool-lusdrender-usdrecord-parity PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 1800
      RESOURCE_LOCK lusdview_semantic_gpu
      LABELS "tools;render-compare;usdrecord")
    add_test(NAME tool-render-compare-viewer-unit
      COMMAND ${Python3_EXECUTABLE}
              ${PROJECT_SOURCE_DIR}/tools/render_compare/test_viewer.py)
    set_tests_properties(tool-render-compare-viewer-unit PROPERTIES
      TIMEOUT 60 LABELS "tools;render-compare;viewer")
    add_test(NAME tool-render-compare-reference-framing
      COMMAND ${Python3_EXECUTABLE}
              ${PROJECT_SOURCE_DIR}/tools/render_compare/test_reference_framing.py)
    set_tests_properties(tool-render-compare-reference-framing PROPERTIES
      TIMEOUT 60 LABELS "tools;render-compare;capture")
    add_test(NAME tool-render-compare-openpbr-profile-parity
      COMMAND ${Python3_EXECUTABLE}
              ${PROJECT_SOURCE_DIR}/tests/feat/openpbr-furnace/check_profiles.py)
    set_tests_properties(tool-render-compare-openpbr-profile-parity PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 300
      RESOURCE_LOCK lusdview_semantic_gpu
      LABELS "tools;render-compare;materialx;openpbr;parity")
  endif()
endif()

if(LIGHTUSD_BUILD_QUICKLOOK)
  add_subdirectory(examples/lusdquicklook)
endif()

if(APPLE AND LIGHTUSD_BUILD_TESTS)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    function(add_metal_material_capture app)
      add_test(NAME ${app}-metal-material-compare
        COMMAND ${Python3_EXECUTABLE}
          ${PROJECT_SOURCE_DIR}/tools/render_compare/check_render_compare.py
          $<TARGET_FILE:${app}> metal ${app})
      set_tests_properties(${app}-metal-material-compare PROPERTIES
        TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS "materialx;mcp;metal")
    endfunction()
    if(TARGET lusdview AND LUSDVIEW_WITH_METAL)
      add_metal_material_capture(lusdview)
    endif()
    if(TARGET lusdrender AND TARGET lightusd_metal_preview)
      add_metal_material_capture(lusdrender)
    endif()
    if(TARGET lmetalview)
      add_metal_material_capture(lmetalview)
    endif()
  endif()
endif()

# ---- Legacy (optional; compiled, not tested) -------------------------------
if(LIGHTUSD_BUILD_LEGACY)
  set(_LIGHTUSD_CONFIGURE_LEGACY_PRODUCT ON)
  add_subdirectory(${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/legacy)
  unset(_LIGHTUSD_CONFIGURE_LEGACY_PRODUCT)
endif()

# Test executables check with assert(); keep it active in Release builds
# (NDEBUG would silently turn every check into a no-op).
# Directories are visited once: the legacy product re-adds this source tree
# as a subdirectory, which made the walk recurse forever.
function(lightusd_keep_test_asserts dir)
  get_property(_visited GLOBAL PROPERTY LIGHTUSD_KEEP_TEST_ASSERTS_VISITED)
  if("${dir}" IN_LIST _visited)
    return()
  endif()
  set_property(GLOBAL APPEND PROPERTY LIGHTUSD_KEEP_TEST_ASSERTS_VISITED "${dir}")
  get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_t IN LISTS _targets)
    get_target_property(_type ${_t} TYPE)
    if(NOT _type STREQUAL "EXECUTABLE")
      continue()
    endif()
    get_target_property(_srcs ${_t} SOURCES)
    foreach(_s IN LISTS _srcs)
      if(_s MATCHES "(^|/)tests/")
        target_compile_options(${_t} PRIVATE -UNDEBUG)
        break()
      endif()
    endforeach()
  endforeach()
  get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_d IN LISTS _subdirs)
    lightusd_keep_test_asserts("${_d}")
  endforeach()
endfunction()
lightusd_keep_test_asserts("${CMAKE_CURRENT_SOURCE_DIR}")

# Serialize every GPU-using test on one shared lock. Tests sharing the
# device under `ctest -j` fail intermittently (VRAM pressure, driver
# contention). A test is a GPU test when it is labelled gpu/vulkan/hip/cuda
# or its name names a GPU backend. Needs CMake >= 3.28 for cross-directory
# test properties; older CMake keeps the per-group locks only.
set(LIGHTUSD_GPU_TEST_EXTRA
    lusdview-core-mesh-materials lusdview-openchess-path-trace
    lusdview-opacity-material
    lusdview-rt-geomsubset-material lightrt-gsplat tool-lusdrender-smoke
    tool-lusdrender-materialx-flake-parity
    tool-lusdrender-materialx-projection-parity
    tool-lusdrender-uvtexture-colorspace-tiles tool-lusdrender-hermite-curves
    tool-lusdrender-gaussian-carrier-dispatch)
function(lightusd_lock_gpu_tests dir)
  get_property(_visited GLOBAL PROPERTY LIGHTUSD_GPU_LOCK_VISITED)
  if("${dir}" IN_LIST _visited)
    return()
  endif()
  set_property(GLOBAL APPEND PROPERTY LIGHTUSD_GPU_LOCK_VISITED "${dir}")
  get_property(_tests DIRECTORY "${dir}" PROPERTY TESTS)
  foreach(_t IN LISTS _tests)
    get_test_property(${_t} LABELS DIRECTORY "${dir}" _labels)
    set(_gpu OFF)
    if(_t IN_LIST LIGHTUSD_GPU_TEST_EXTRA OR
       _t MATCHES "-(vk|vkr|hip|cuda|gpu|vulkan|rt)(-|$)")
      set(_gpu ON)
    endif()
    foreach(_l IN ITEMS gpu vulkan hip cuda)
      if(_labels AND _l IN_LIST _labels)
        set(_gpu ON)
      endif()
    endforeach()
    if(_gpu)
      set_property(TEST ${_t} DIRECTORY "${dir}" APPEND PROPERTY
                   RESOURCE_LOCK lightusd_gpu_device)
    endif()
  endforeach()
  get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_d IN LISTS _subdirs)
    lightusd_lock_gpu_tests("${_d}")
  endforeach()
endfunction()
if(NOT CMAKE_VERSION VERSION_LESS 3.28)
  lightusd_lock_gpu_tests("${CMAKE_CURRENT_SOURCE_DIR}")
endif()
