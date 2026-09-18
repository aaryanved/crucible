add_library(crucible_planners STATIC
  registry/registry.cpp
  sdk/examples/straight_planner.cpp
  sdk/examples/fault_planners.cpp
  pdm_baseline/pdm_planner.cpp)

add_executable(crucible-planner-host host/planner_host.cpp)
target_link_libraries(crucible-planner-host PRIVATE crucible_planners)
target_include_directories(crucible_planners PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/registry)
target_link_libraries(crucible_planners PUBLIC crucible_core)
