#pragma once
#include <database/DatabaseResult.h>
#include <utilities/Expected.h>
#include <cstdint>

namespace netscope::storage
{
	class IDatabase;

	class SchemaManager
	{
	public:
		static constexpr uint16_t CURRENT_DB_SCHEMA_VERSION = 5;

		DatabaseResult Initialize(IDatabase& db);
		Expected<uint16_t, DatabaseResult> GetCurrentVersion(IDatabase& db);

	private:
		DatabaseResult EnsureVersionTableBootstrap(IDatabase& db, uint16_t& outVersion);
		DatabaseResult MigrateToV1(IDatabase& db);
		DatabaseResult MigrateToV2(IDatabase& db);
		DatabaseResult MigrateToV3(IDatabase& db);
		DatabaseResult MigrateToV4(IDatabase& db);
		DatabaseResult MigrateToV5(IDatabase& db);
	};
}