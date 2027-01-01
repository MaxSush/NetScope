add_executable (FlowTail   
	"main.cpp"
)

set_target_properties(FlowTail PROPERTIES OUTPUT_NAME "flowtaild")

target_include_directories(FlowTail
    PUBLIC
        ${PROJECT_SOURCE_DIR}
)

target_link_libraries(FlowTail PRIVATE
    FlowTailApplication
    FlowTailFlow
    FlowTailPacketCapture
    FlowTailProcess
    FlowTailProcessor
)

target_compile_options(FlowTail PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

target_compile_definitions(FlowTail PRIVATE
    FLOWTAIL_VERSION="${PROJECT_VERSION}"
)

set(DEV_CONFIG_STAGE "${CMAKE_CURRENT_BINARY_DIR}/flowtail-config.dev.toml")
add_custom_command(
    OUTPUT "${DEV_CONFIG_STAGE}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/scripts/flowtail-config.dev.toml"
        "${DEV_CONFIG_STAGE}"
    DEPENDS "${PROJECT_SOURCE_DIR}/scripts/flowtail-config.dev.toml"
    COMMENT "Copying flowtail-config.dev.toml"
)
add_custom_target(FlowTailDevConfig ALL DEPENDS "${DEV_CONFIG_STAGE}")
add_dependencies(FlowTail FlowTailDevConfig)

install(TARGETS FlowTail RUNTIME DESTINATION bin)

