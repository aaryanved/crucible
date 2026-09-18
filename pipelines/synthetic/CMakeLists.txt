add_library(crucible_synth STATIC generator.cpp)
target_include_directories(crucible_synth PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(crucible_synth PUBLIC crucible_core)
