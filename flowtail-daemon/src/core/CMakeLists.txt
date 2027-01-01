add_library(FlowTailCore STATIC
   "logger/Logger.cpp"
   "time/Timer.cpp"
   "threading/Thread.cpp"
   "event/EventBus.cpp"
   "event/EventQueue.h"
   "hash/HashUtils.h" 
   "time/TimeUtils.h" 
   "format/ByteFormatter.cpp" "format/ByteFormatter.h" 
   "utilities/Expected.h"
   "config/CliOptions.h" "config/CliOptions.cpp"
   "config/Config.h" "config/ConfigLoader.cpp"
   "config/RuntimeInfo.h" "config/RuntimeInfo.cpp"
)

target_include_directories(FlowTailCore
    PUBLIC
       ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(FlowTailCore
    PUBLIC
        fmt::fmt
        spdlog::spdlog
    PRIVATE
        tomlplusplus::tomlplusplus
)

target_compile_features(FlowTailCore PUBLIC cxx_std_17)