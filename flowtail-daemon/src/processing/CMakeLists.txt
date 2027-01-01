add_library(FlowTailProcessor STATIC
    "dispatcher/INetworkEventProcessor.h"
    "dispatcher/PacketDispatcher.cpp"
    "coordinator/NetworkCoordinator.cpp" 
    "pipeline/ProcessingPipeline.h" "pipeline/ProcessingPipeline.cpp" 
    "lifecycle/LifecycleScheduler.h" "lifecycle/LifecycleScheduler.cpp"  
  )

target_include_directories(FlowTailProcessor
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(FlowTailProcessor
    PUBLIC
    FlowTailShared
)

target_compile_features(FlowTailProcessor PUBLIC cxx_std_17)