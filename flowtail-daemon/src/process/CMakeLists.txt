add_library(FlowTailProcess STATIC
    "ProcessManager.cpp"
    "SocketResolver.cpp"
)

 target_include_directories(FlowTailProcess
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(FlowTailProcess
    PUBLIC
    FlowTailShared
)

target_compile_features(FlowTailProcess PUBLIC cxx_std_17)