add_library(FlowTailFlow STATIC
    "model/Flow.h" "model/Flow.cpp"  
    "storage/FlowTable.cpp" "storage/FlowTable.h" 
    "manager/FlowManager.cpp" "manager/FlowManager.h"
    "net/InterfaceResolver.h" "net/InterfaceResolver.cpp"
)

target_include_directories(FlowTailFlow
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(FlowTailFlow
    PUBLIC
    FlowTailShared
)

target_compile_features(FlowTailFlow PUBLIC cxx_std_17)