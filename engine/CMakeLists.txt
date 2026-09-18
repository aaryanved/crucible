add_library(crucible_core STATIC
  src/scenario/lane_map.cpp
  src/scenario/scenario.cpp
  src/ego/ego_model.cpp
  src/agents/agents.cpp
  src/metrics/metrics.cpp
  src/trace/trace.cpp
  src/sim/geometry.cpp
  src/sim/simulator.cpp
  src/ipc/shm.cpp
  src/ipc/process_endpoint.cpp)
add_dependencies(crucible_core fbs_gen)
target_include_directories(crucible_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/planners/sdk/include
  ${GEN_DIR}
  ${FLATBUFFERS_INCLUDE_DIR}
  ${ZSTD_INCLUDE_DIR})
target_link_libraries(crucible_core PUBLIC ${ZSTD_LIBRARY} Threads::Threads)
