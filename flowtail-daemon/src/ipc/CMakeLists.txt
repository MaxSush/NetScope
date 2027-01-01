
add_library(FlowTailIpc STATIC
	"protocol/WireProtocol.h" "protocol/WireProtocol.cpp"
	"connection/ClientConnection.h" "connection/ClientConnection.cpp" 
	"connection/ReplayBuffer.h" "connection/ReplayBuffer.cpp" 
	"mapper/IpcMapper.h" "mapper/IpcMapper.cpp"
	"server/IpcStreamServer.h" "server/IpcStreamServer.cpp"
)

target_include_directories(FlowTailIpc
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(FlowTailIpc
	PUBLIC
		FlowTailShared
		FlowTailCore
		FlowtailHostname
)

target_compile_features(FlowTailIpc PUBLIC cxx_std_17)