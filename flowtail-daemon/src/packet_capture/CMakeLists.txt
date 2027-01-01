find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBBPF REQUIRED libbpf)

add_subdirectory("bpf")

add_library(FlowTailPacketCapture STATIC
    "loader/BpfLoader.cpp"
    "loader/HostnameLoader.cpp"
    "runtime/CaptureRuntime.h" "runtime/CaptureRuntime.cpp"
)

target_include_directories(FlowTailPacketCapture 
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${LIBBPF_INCLUDE_DIRS}
)

target_link_libraries(FlowTailPacketCapture
    PUBLIC
        FlowTailShared
        FlowtailHostname
        ${LIBBPF_LIBRARIES}
)

add_dependencies(
    FlowTailPacketCapture  FlowTailBPFPrograms
)

target_compile_features(FlowTailPacketCapture PUBLIC cxx_std_17)