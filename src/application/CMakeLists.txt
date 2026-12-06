add_library(NetScopeApplication STATIC
    "NetscopeApplication.cpp"
    
)

target_include_directories(NetScopeApplication
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(NetScopeApplication
    PUBLIC
    NetScopeCore
    NetScopeProcess
    NetScopeProcessor
    NetScopeFlow
    NetScopePacketCapture
    NetScopeStorage
    NetScopeIpc
)

target_compile_features(NetScopeApplication PUBLIC cxx_std_17)