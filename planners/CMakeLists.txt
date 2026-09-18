add_library(crucible_planners STATIC
  registry/registry.cpp
  sdk/examples/straight_planner.cpp
  pdm_baseline/pdm_planner.cpp)
target_include_directories(crucible_planners PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/registry)
target_link_libraries(crucible_planners PUBLIC crucible_core)
