find_package(SQLite3 REQUIRED)

add_library(NetScopeStorage STATIC
    "database/IDatabase.h"
    "database/SQLiteDatabase.cpp"
    "database/SQLiteDatabase.h" "database/DatabaseResult.h" "schema/SchemaManager.h" "schema/SchemaManager.cpp"
    "database/Statement.h" "database/Statement.cpp"  
    "repository/ProcessRepository.h" "repository/IProcessRepository.h" "repository/ProcessRepository.cpp" 
    "repository/IFlowRepository.h" "repository/FlowRepository.cpp" "repository/FlowRepository.h" 
    "persistence/PersistenceService.h" "persistence/PersistenceService.cpp" 
    "repository/AppStateRepository.h" "repository/AppStateRepository.cpp"
    "repository/BandwidthRepository.cpp" "repository/BandwidthRepository.h"
    "repository/InterfaceBandwidthRepository.h" "repository/InterfaceBandwidthRepository.cpp"
    "query/SQLiteQueryProvider.h" "query/SQLiteQueryProvider.cpp"
)

target_include_directories(NetScopeStorage
    PUBLIC
       ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(NetScopeStorage
    PRIVATE
    SQLite::SQLite3

    NetScopeShared
    NetscopeHostname
    NetScopeFlow
)

target_compile_features(NetScopeStorage PUBLIC cxx_std_17)
