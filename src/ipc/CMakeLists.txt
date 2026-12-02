
add_library(NetScopeIpc STATIC
	"protocol/WireProtocol.h" "protocol/WireProtocol.cpp"
	"connection/ClientConnection.h" "connection/ClientConnection.cpp" 
	"connection/ReplayBuffer.h" "connection/ReplayBuffer.cpp" 
	"mapper/IpcMapper.h" "mapper/IpcMapper.cpp"
	"server/IpcStreamServer.h" "server/IpcStreamServer.cpp"
)

target_include_directories(NetScopeIpc
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(NetScopeIpc
	PUBLIC
		NetScopeShared
		NetScopeCore
		NetscopeHostname
)

target_compile_features(NetScopeIpc PUBLIC cxx_std_17)