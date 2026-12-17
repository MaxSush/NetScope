add_executable (NetScope   
	"main.cpp"
)

set_target_properties(NetScope PROPERTIES OUTPUT_NAME "netscoped")

target_include_directories(NetScope
    PUBLIC
        ${PROJECT_SOURCE_DIR}
)

target_link_libraries(NetScope PRIVATE
    NetScopeApplication
    NetScopeFlow
    NetScopePacketCapture
    NetScopeProcess
    NetScopeProcessor
)

target_compile_options(NetScope PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

target_compile_definitions(NetScope PRIVATE
    NETSCOPE_VERSION="${PROJECT_VERSION}"
)

install(TARGETS NetScope RUNTIME DESTINATION bin)

