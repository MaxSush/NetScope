
set(PACKET_MONITOR_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/packet_monitor.bpf.c
)
set(HOSTNAME_CAPTURE_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/hostname_capture.bpf.c
)

set(PACKET_MONITOR_OBJ
    ${CMAKE_CURRENT_BINARY_DIR}/packet_monitor.bpf.o
)
set(HOSTNAME_CAPTURE_OBJ
    ${CMAKE_CURRENT_BINARY_DIR}/hostname_capture.bpf.o
)

if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(BPF_TARGET_ARCH "arm64")
else()
    set(BPF_TARGET_ARCH "x86")
endif()

set(VMLINUX_HEADER ${CMAKE_CURRENT_SOURCE_DIR}/vmlinux.h)
set(VMLINUX_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
if (NOT EXISTS ${VMLINUX_HEADER})
    set(VMLINUX_HEADER ${CMAKE_CURRENT_BINARY_DIR}/vmlinux.h)
    set(VMLINUX_INCLUDE_DIR ${CMAKE_CURRENT_BINARY_DIR})
    find_program(BPFTOOL_EXECUTABLE bpftool PATHS /usr/local/sbin /usr/sbin /sbin)
    if (NOT BPFTOOL_EXECUTABLE)
        message(FATAL_ERROR "vmlinux.h not found in ${CMAKE_CURRENT_SOURCE_DIR} and bpftool executable not found")
    endif()
    if (NOT EXISTS /sys/kernel/btf/vmlinux)
        message(FATAL_ERROR "vmlinux.h not found in ${CMAKE_CURRENT_SOURCE_DIR} and /sys/kernel/btf/vmlinux is missing")
    endif()
    add_custom_command(
        OUTPUT ${VMLINUX_HEADER}
        COMMAND ${BPFTOOL_EXECUTABLE} btf dump file /sys/kernel/btf/vmlinux format c > vmlinux.h.tmp
        COMMAND ${CMAKE_COMMAND} -E rename vmlinux.h.tmp ${VMLINUX_HEADER}
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        COMMENT "Generating vmlinux.h from /sys/kernel/btf/vmlinux"
    )
endif()

add_custom_command(
    OUTPUT 
        ${PACKET_MONITOR_OBJ}

    COMMAND 
        clang -target bpf -D__TARGET_ARCH_${BPF_TARGET_ARCH} -O2 -g 
        -I${CMAKE_CURRENT_SOURCE_DIR} 
        -I${VMLINUX_INCLUDE_DIR}
        -I${LIBBPF_INCLUDE_DIRS} 
        -c ${PACKET_MONITOR_SOURCE} 
        -o ${PACKET_MONITOR_OBJ}

    DEPENDS 
        ${PACKET_MONITOR_SOURCE} 
        ${VMLINUX_HEADER} 
        ${CMAKE_CURRENT_SOURCE_DIR}/bpf_network_event.h

    COMMENT "Building packet_monitor BPF"
)

add_custom_command(
    OUTPUT 
        ${HOSTNAME_CAPTURE_OBJ}

    COMMAND 
        clang -target bpf -D__TARGET_ARCH_${BPF_TARGET_ARCH} -O2 -g 
        -I${CMAKE_CURRENT_SOURCE_DIR} 
        -I${VMLINUX_INCLUDE_DIR}
        -I${LIBBPF_INCLUDE_DIRS} 
        -c ${HOSTNAME_CAPTURE_SOURCE} 
        -o ${HOSTNAME_CAPTURE_OBJ}

    DEPENDS 
        ${HOSTNAME_CAPTURE_SOURCE} 
        ${VMLINUX_HEADER} 
        ${CMAKE_CURRENT_SOURCE_DIR}/bpf_hostname_event.h

    COMMENT "Building hostname_capture BPF"
)

set(PACKET_MONITOR_STAGE ${CMAKE_BINARY_DIR}/app/netscope/packet_monitor.bpf.o)
set(HOSTNAME_CAPTURE_STAGE ${CMAKE_BINARY_DIR}/app/netscope/hostname_capture.bpf.o)

add_custom_command(
    OUTPUT ${PACKET_MONITOR_STAGE} ${HOSTNAME_CAPTURE_STAGE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/app/netscope
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PACKET_MONITOR_OBJ} ${PACKET_MONITOR_STAGE}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${HOSTNAME_CAPTURE_OBJ} ${HOSTNAME_CAPTURE_STAGE}
    DEPENDS ${PACKET_MONITOR_OBJ} ${HOSTNAME_CAPTURE_OBJ}
    COMMENT "Copying BPF objects"
)

add_custom_target(
    NetScopeBPFPrograms ALL
    DEPENDS ${PACKET_MONITOR_STAGE} ${HOSTNAME_CAPTURE_STAGE}
)

install(FILES ${PACKET_MONITOR_OBJ} ${HOSTNAME_CAPTURE_OBJ}
    DESTINATION lib/netscope
)
