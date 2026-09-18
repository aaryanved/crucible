cmake_minimum_required(VERSION 3.24)
project(crucible VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(CRUCIBLE_BUILD_TESTS "Build unit tests" ON)
option(CRUCIBLE_WITH_ONNX "Build the learned planner against ONNX Runtime" ON)

# Floating point is pinned: no FMA contraction, no fast-math, strict
# evaluation. See docs/determinism.md.
set(CRUCIBLE_FP_FLAGS -ffp-contract=off -fno-fast-math -fno-finite-math-only)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  list(APPEND CRUCIBLE_FP_FLAGS -msse2 -mfpmath=sse)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  list(APPEND CRUCIBLE_FP_FLAGS -ffp-model=strict -Wno-overriding-option)
endif()
add_compile_options(-Wall -Wextra ${CRUCIBLE_FP_FLAGS})

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

find_package(Threads REQUIRED)
find_path(ZSTD_INCLUDE_DIR zstd.h HINTS /opt/homebrew/include /usr/local/include)
find_library(ZSTD_LIBRARY NAMES zstd HINTS /opt/homebrew/lib /usr/local/lib)
find_program(FLATC flatc REQUIRED)
find_path(FLATBUFFERS_INCLUDE_DIR flatbuffers/flatbuffers.h HINTS /opt/homebrew/include /usr/local/include
          ${CMAKE_SOURCE_DIR}/third_party/flatbuffers/include)
if(NOT ZSTD_LIBRARY OR NOT FLATBUFFERS_INCLUDE_DIR)
  message(FATAL_ERROR "zstd and flatbuffers are required")
endif()

set(SCHEMA ${CMAKE_SOURCE_DIR}/engine/schema/scenario.fbs)
set(GEN_DIR ${CMAKE_BINARY_DIR}/generated)
add_custom_command(
  OUTPUT ${GEN_DIR}/scenario_generated.h
  COMMAND ${FLATC} --cpp -o ${GEN_DIR} ${SCHEMA}
  DEPENDS ${SCHEMA}
  COMMENT "flatc scenario.fbs")
add_custom_target(fbs_gen DEPENDS ${GEN_DIR}/scenario_generated.h)

add_subdirectory(engine)
add_subdirectory(planners)
add_subdirectory(pipelines/synthetic)
add_subdirectory(engine/cli)
if(CRUCIBLE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(engine/tests)
endif()
add_subdirectory(engine/bench)
