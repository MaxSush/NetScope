#include "SQLiteDatabase.h"
#include <logger/Logger.h>
#include <sqlite3.h>

namespace netscope::storage
{
	SQLiteDatabase::SQLiteDatabase()
	{
	}

	SQLiteDatabase::~SQLiteDatabase()
	{
		Close();
	}

	DatabaseResult SQLiteDatabase::Open(const std::string& path)
	{
		if (m_db != nullptr)
		{
			return DatabaseResult::Ok();
		}

		int result = sqlite3_open(path.c_str(), &m_db);
		if (result != SQLITE_OK)
		{
			std::string msg = m_db ? sqlite3_errmsg(m_db) : "sqlite3_open failed";
			Close();
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::OPEN_FAILED, "SQLiteDatabase::Open|DatabaseError::OPEN_FAILED|" + msg);
		}

		LOG_DEBUG("[storage] Opened SQLite database mode=rw path='{}'", path);
		return DatabaseResult::Ok();
	}

	DatabaseResult SQLiteDatabase::OpenReadOnly(const std::string& path)
	{
		if (m_db != nullptr)
		{
			return DatabaseResult::Ok();
		}

		int result = sqlite3_open_v2(
			path.c_str(),
			&m_db,
			SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX,
			nullptr);
		if (result != SQLITE_OK)
		{
			std::string msg = m_db ? sqlite3_errmsg(m_db) : "sqlite3_open_v2 failed";
			Close();
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::OPEN_FAILED,
				"SQLiteDatabase::OpenReadOnly|" + msg);
		}

		auto res = Execute("PRAGMA busy_timeout = 5000;");
		if (!res)
		{
			Close();
			return res;
		}

		res = Execute("PRAGMA query_only = ON;");
		if (!res)
		{
			Close();
			return res;
		}

		LOG_DEBUG("[storage] Opened SQLite database mode=ro path='{}'", path);
		return DatabaseResult::Ok();
	}

	void SQLiteDatabase::Close()
	{
		if (m_db != nullptr)
		{
			sqlite3_close(m_db);
			m_db = nullptr;
		}
	}

	bool SQLiteDatabase::IsOpen() const
	{
		return m_db != nullptr;
	}

	DatabaseResult SQLiteDatabase::Execute(const std::string& sql)
	{
		if (!IsOpen())
		{
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::NOT_OPEN, "Database is not opened.");
		}
		char* error_msg = nullptr;

		int result = sqlite3_exec(m_db, sql.c_str(), nullptr, nullptr, &error_msg);

		if (result != SQLITE_OK)
		{
			std::string msg = (error_msg != nullptr) ? error_msg : "Unknown SQLITE error.";
			if (error_msg != nullptr) 
			{
				sqlite3_free(error_msg);
			}
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::EXECUTE_FAILED, sql + " | " + msg);
		}

		return DatabaseResult::Ok();
	}

	DatabaseResult SQLiteDatabase::Prepare(const std::string& sql, std::unique_ptr<Statement>& statement)
	{
		if (!IsOpen())
		{
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::NOT_OPEN, "Database is not opened.");
		}

		sqlite3_stmt* stmt = nullptr;

		int rc = sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr);

		if (rc != SQLITE_OK)
		{
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::PREPARE_FAILED, std::string("Failed to prepare statement: ") + sqlite3_errmsg(m_db));
		}

		statement = std::make_unique<Statement>(stmt);
		
		return DatabaseResult::Ok();
	}

	DatabaseResult SQLiteDatabase::BeginTransaction()
	{
		return Execute("BEGIN TRANSACTION;");
	}

	DatabaseResult SQLiteDatabase::Commit()
	{
		return Execute("COMMIT;");
	}

	DatabaseResult SQLiteDatabase::Rollback()
	{
		return Execute("ROLLBACK;");
	}

	DatabaseResult netscope::storage::SQLiteDatabase::CheckpointWal()
	{
		if (!IsOpen())
		{
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::NOT_OPEN, "Database is not opened.");
		}

		int logFrames = 0;
		int checkpointedFrames = 0;
		int rc = sqlite3_wal_checkpoint_v2(m_db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, &logFrames, &checkpointedFrames);
		if (rc != SQLITE_OK)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::EXECUTE_FAILED,
				std::string("WAL checkpoint failed: ") + sqlite3_errmsg(m_db));
		}

		if (logFrames > 0 && checkpointedFrames < logFrames)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::EXECUTE_FAILED,
				"WAL checkpoint incomplete (busy frames remaining)");
		}

		LOG_DEBUG("[storage] WAL checkpoint completed log_frames={} checkpointed_frames={}",
			logFrames, checkpointedFrames);
		return DatabaseResult::Ok();
	}
}