add_library(FlowTailApplication STATIC
    "FlowtailApplication.cpp"
    
)

target_include_directories(FlowTailApplication
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(FlowTailApplication
    PUBLIC
    FlowTailCore
    FlowTailProcess
    FlowTailProcessor
    FlowTailFlow
    FlowTailPacketCapture
    FlowTailStorage
    FlowTailIpc
)

target_compile_features(FlowTailApplication PUBLIC cxx_std_17)