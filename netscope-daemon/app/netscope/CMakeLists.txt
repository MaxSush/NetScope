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

set(DEV_CONFIG_STAGE "${CMAKE_CURRENT_BINARY_DIR}/netscope-config.dev.toml")
add_custom_command(
    OUTPUT "${DEV_CONFIG_STAGE}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/scripts/netscope-config.dev.toml"
        "${DEV_CONFIG_STAGE}"
    DEPENDS "${PROJECT_SOURCE_DIR}/scripts/netscope-config.dev.toml"
    COMMENT "Copying netscope-config.dev.toml"
)
add_custom_target(NetScopeDevConfig ALL DEPENDS "${DEV_CONFIG_STAGE}")
add_dependencies(NetScope NetScopeDevConfig)

install(TARGETS NetScope RUNTIME DESTINATION bin)

