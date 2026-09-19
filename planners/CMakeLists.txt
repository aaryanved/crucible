add_library(crucible_planners STATIC
  registry/registry.cpp
  learned/features.cpp
  sdk/examples/straight_planner.cpp
  sdk/examples/fault_planners.cpp
  pdm_baseline/pdm_planner.cpp)

add_executable(crucible-planner-host host/planner_host.cpp)
target_link_libraries(crucible-planner-host PRIVATE crucible_planners)
target_include_directories(crucible_planners PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/registry ${CMAKE_CURRENT_SOURCE_DIR}/learned)
target_link_libraries(crucible_planners PUBLIC crucible_core)

# The learned planner needs ONNX Runtime; without it the registry reports
# that the planner is unavailable.
if(CRUCIBLE_WITH_ONNX)
  find_path(ORT_INCLUDE_DIR onnxruntime_cxx_api.h
    HINTS /opt/homebrew/opt/onnxruntime/include/onnxruntime /usr/local/include/onnxruntime /opt/onnxruntime/include /opt/onnxruntime/include/onnxruntime)
  find_library(ORT_LIBRARY onnxruntime HINTS /opt/homebrew/opt/onnxruntime/lib /usr/local/lib /opt/onnxruntime/lib)
  if(ORT_INCLUDE_DIR AND ORT_LIBRARY)
    target_sources(crucible_planners PRIVATE learned/learned_planner.cpp)
    target_include_directories(crucible_planners PRIVATE ${ORT_INCLUDE_DIR})
    target_link_libraries(crucible_planners PUBLIC ${ORT_LIBRARY})
    target_compile_definitions(crucible_planners PRIVATE CRUCIBLE_HAVE_ONNX=1)
    message(STATUS "learned planner: ONNX Runtime ${ORT_LIBRARY}")
  else()
    message(STATUS "learned planner: ONNX Runtime not found, disabled")
  endif()
endif()
