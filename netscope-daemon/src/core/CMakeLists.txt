add_library(NetScopeCore STATIC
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

target_include_directories(NetScopeCore
    PUBLIC
       ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(NetScopeCore
    PUBLIC
        fmt::fmt
        spdlog::spdlog
    PRIVATE
        tomlplusplus::tomlplusplus
)

target_compile_features(NetScopeCore PUBLIC cxx_std_17)