find_package(Threads REQUIRED)

add_executable(NetScopeTests
    "tests.cpp"
    "SQLiteDatabaseTest.cpp"
    "ConfigLoaderTest.cpp"
    "ipc/IpcStreamTests.cpp"
    "hardening/Phase2HardeningTests.cpp"
    "presentation/ConsoleReporterTests.cpp"
    "process/ProcessHierarchyTests.cpp"
    "processing/NetworkCoordinatorHierarchyTests.cpp"
    "storage/ProcessHierarchyStorageTests.cpp" )

target_link_libraries(NetScopeTests
    PRIVATE
        GTest::gtest_main
        Threads::Threads
        NetScopeFlow     
        NetScopeProcess    
        NetScopeCore       
        NetScopeShared
        NetscopeHostname
        NetScopeProcessor
        NetScopeStorage
        NetScopePresentation
        NetScopePacketCapture
        NetScopeIpc
)

add_executable(IpcTestClient
    "ipc/IpcTestClient.cpp")

target_link_libraries(IpcTestClient
    PRIVATE
        NetScopeIpc
        NetScopeCore
        NetScopeShared
        NetscopeHostname
)

include(GoogleTest)
gtest_discover_tests(NetScopeTests)