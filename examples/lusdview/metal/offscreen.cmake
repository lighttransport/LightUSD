# SPDX-License-Identifier: Apache-2.0
option(LIGHTUSD_WITH_METAL_RASTER "Build the shared offscreen Metal renderer" ${APPLE})
if(APPLE AND LIGHTUSD_WITH_METAL_RASTER AND NOT TARGET lightusd_metal_preview)
  set(metal_dir "${CMAKE_CURRENT_LIST_DIR}")
  get_filename_component(repo_root "${metal_dir}/../../.." ABSOLUTE)
  add_library(lightusd_metal_preview STATIC "${metal_dir}/metal_renderer.cc")
  target_compile_features(lightusd_metal_preview PRIVATE cxx_std_17)
  target_compile_definitions(lightusd_metal_preview
      INTERFACE HAVE_METAL=1
      PRIVATE LUSDVIEW_METAL_OFFSCREEN=1 HAVE_METAL=1)
  target_include_directories(lightusd_metal_preview SYSTEM PRIVATE
      "${repo_root}/examples/common/metalcpp")
  target_include_directories(lightusd_metal_preview PUBLIC "${metal_dir}/.."
      PRIVATE "${repo_root}/src" "${repo_root}/src/external")
  target_link_libraries(lightusd_metal_preview PRIVATE lightusd_render_material
      "-framework Metal" "-framework QuartzCore" "-framework Foundation")
endif()
