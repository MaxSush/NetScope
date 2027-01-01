find_package(Threads REQUIRED)

add_executable(FlowTailTests
    "tests.cpp"
    "SQLiteDatabaseTest.cpp"
    "ConfigLoaderTest.cpp"
    "ipc/IpcStreamTests.cpp"
    "hardening/Phase2HardeningTests.cpp"
    "hardening/Phase4TelemetryAndLoadTests.cpp"
    "process/ProcessHierarchyTests.cpp"
    "processing/NetworkCoordinatorHierarchyTests.cpp"
    "storage/ProcessHierarchyStorageTests.cpp" )

target_link_libraries(FlowTailTests
    PRIVATE
        GTest::gtest_main
        Threads::Threads
        FlowTailFlow     
        FlowTailProcess    
        FlowTailCore       
        FlowTailShared
        FlowtailHostname
        FlowTailProcessor
        FlowTailStorage
        FlowTailPacketCapture
        FlowTailIpc
)

add_executable(IpcTestClient
    "ipc/IpcTestClient.cpp")

target_link_libraries(IpcTestClient
    PRIVATE
        FlowTailIpc
        FlowTailCore
        FlowTailShared
        FlowtailHostname
)

include(GoogleTest)
gtest_discover_tests(FlowTailTests)