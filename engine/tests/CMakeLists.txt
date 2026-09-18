include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(engine_tests
  test_dmath.cpp
  test_ego_model.cpp
  test_lane_map.cpp
  test_simulation.cpp
  test_ipc.cpp)
target_compile_definitions(engine_tests PRIVATE CRUCIBLE_BIN_DIR="${CMAKE_BINARY_DIR}/bin")
add_dependencies(engine_tests crucible-planner-host)
target_link_libraries(engine_tests PRIVATE crucible_core crucible_planners crucible_synth GTest::gtest_main)
include(GoogleTest)
gtest_discover_tests(engine_tests DISCOVERY_TIMEOUT 60)
