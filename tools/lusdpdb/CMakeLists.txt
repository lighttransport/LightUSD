add_executable(lusdpdb main.cc)
target_link_libraries(lusdpdb PRIVATE lightusd_core)
set_target_properties(lusdpdb PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
