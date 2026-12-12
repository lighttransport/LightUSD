# D3D12 compute path tracer (doc/d3d12-slang-plan.md M3). Windows only; needs
# the Slang toolchain with DXIL (slang/slang.cmake: lusdview_slang_d3d12).
add_library(lightusd_d3d12_tracer OBJECT d3d12/d3d12_raytracer.cc)
add_dependencies(lightusd_d3d12_tracer lusdview_slang_d3d12)
target_compile_features(lightusd_d3d12_tracer PRIVATE cxx_std_17)
target_compile_definitions(lightusd_d3d12_tracer PRIVATE
    $<TARGET_PROPERTY:${EXAMPLE_TARGET},COMPILE_DEFINITIONS>)
target_compile_options(lightusd_d3d12_tracer PRIVATE
    $<TARGET_PROPERTY:${EXAMPLE_TARGET},COMPILE_OPTIONS>)
target_include_directories(lightusd_d3d12_tracer PRIVATE
    $<TARGET_PROPERTY:${EXAMPLE_TARGET},INCLUDE_DIRECTORIES>
    ${LUSDVIEW_SLANG_OUT})
target_sources(${EXAMPLE_TARGET} PRIVATE $<TARGET_OBJECTS:lightusd_d3d12_tracer>)
target_compile_definitions(${EXAMPLE_TARGET} PRIVATE LUSDVIEW_HAVE_D3D12=1)
if(LUSDVIEW_SLANG_HAVE_WF)
  target_compile_definitions(lightusd_d3d12_tracer PRIVATE LUSDVIEW_D3D12_HAVE_WF=1)
endif()
target_link_libraries(${EXAMPLE_TARGET} PRIVATE d3d12 dxgi)
message(STATUS "lusdview: D3D12 compute path tracer ENABLED (--d3d12)")
