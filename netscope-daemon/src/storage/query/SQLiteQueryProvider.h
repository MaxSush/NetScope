#pragma once

#include <database/SQLiteDatabase.h>
#include <query/ITelemetryQueryProvider.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace netscope::storage
{
	/// Read-only WAL SQLite query adapter implementing `query::ITelemetryQueryProvider`.
	/// Uses its own `SQLITE_OPEN_READONLY` connection so snapshot and history queries
	/// never block on or contend with `PersistenceService`'s write connection.
	class SQLiteQueryProvider final : public query::ITelemetryQueryProvider
	{
	public:
		static constexpr uint32_t kMaxSnapshotRows = 50000;
		static constexpr uint32_t kMaxHistoryLimit = 1000;

		SQLiteQueryProvider() = default;
		~SQLiteQueryProvider() override;

		SQLiteQueryProvider(const SQLiteQueryProvider&) = delete;
		SQLiteQueryProvider& operator=(const SQLiteQueryProvider&) = delete;

		DatabaseResult Open(const std::string& dbPath);
		void Close();
		bool IsOpen() const;

		Expected<query::SnapshotData, query::TelemetryQueryError> QuerySnapshot(
			std::optional<uint32_t> uidFilter) override;

		Expected<query::HistoryData, query::TelemetryQueryError> QueryHistory(
			std::optional<uint32_t> uidFilter,
			const query::HistoryQuery& query) override;

	private:
		mutable std::mutex m_mutex;
		SQLiteDatabase m_db;
	};
}
