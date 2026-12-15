# SPDX-License-Identifier: Apache-2.0
get_filename_component(repo_root "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(mtlx_dir "${repo_root}/src/external/lightrt/mtlxrender")
add_library(lightusd_render_material STATIC
  lightrt_mtlx_bridge.cc
  lightrt_mtlx_graph_compile.cc
  lightrt_mtlx_graph_phases.cc
  mtlx_graph_opt.cc
  lightrt_mtlx_pack.cc
  mtlx_graph_slots.cc
  raster_surface.cc
  lightrt_mtlx_texture.c
  ${mtlx_dir}/color.c
  ${mtlx_dir}/mtlx_doc.c
  ${mtlx_dir}/mtlx_eval.c
  ${mtlx_dir}/mtlx_xml.c)

target_compile_features(lightusd_render_material PUBLIC cxx_std_17 PRIVATE c_std_11)
target_include_directories(lightusd_render_material PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${repo_root}/examples/common)
target_include_directories(lightusd_render_material PRIVATE
  ${repo_root}/src
  ${repo_root}/src/external
  ${mtlx_dir})
target_link_libraries(lightusd_render_material PUBLIC
  tydra lightusd_preview_images lightusd_core)
if(COMMAND add_sanitizers)
  add_sanitizers(lightusd_render_material)
endif()
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(lightusd_render_material PRIVATE
    $<$<COMPILE_LANGUAGE:C>:-w>)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # Closure lowering is driven by authored topology and takes much longer to
  # compile at -O1. It runs only while importing MaterialX graphs.
  set_source_files_properties(lightrt_mtlx_graph_compile.cc PROPERTIES
    COMPILE_OPTIONS "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:-O0>")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS raster_surface.shader)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/raster_surface.shader" shader)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/raster_surface_shader.inc"
  "static const char kRasterSurfaceShader[] = R\"graph(\n${shader}\n)graph\";\n")
target_include_directories(lightusd_render_material PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
