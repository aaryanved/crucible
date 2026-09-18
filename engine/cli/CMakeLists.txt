add_executable(crucible-sim main.cpp)
target_link_libraries(crucible-sim PRIVATE crucible_core crucible_planners crucible_synth)
