#include "SchemaManager.h"

#include <database/IDatabase.h>
#include <database/Statement.h>
#include <logger/Logger.h>

#include <limits>
#include <memory>
#include <string>

namespace netscope::storage
{
	DatabaseResult SchemaManager::Initialize(IDatabase& db)
	{
		auto result = db.Execute("PRAGMA journal_mode = WAL;");
		if (!result)
		{
			return result;
		}

		result = db.Execute("PRAGMA foreign_keys = ON;");
		if (!result)
		{
			return result;
		}

		result = db.Execute("PRAGMA busy_timeout = 5000;");
		if (!result)
		{
			return result;
		}

		uint16_t currentVersion = 0;
		result = EnsureVersionTableBootstrap(db, currentVersion);
		if (!result)
		{
			return result;
		}

		if (currentVersion > CURRENT_DB_SCHEMA_VERSION)
		{
			LOG_ERROR("[storage] Unsupported database schema version current_version={} max_supported={}",
				currentVersion, CURRENT_DB_SCHEMA_VERSION);
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::STEP_FAILED,
				"Unsupported database schema version: " + std::to_string(currentVersion));
		}

		const uint16_t startVersion = currentVersion;
		auto runMigration = [&](uint16_t targetVersion, auto fn) -> DatabaseResult
		{
			LOG_INFO("[storage] Applying database schema migration target_version={}", targetVersion);
			auto migRes = fn(db);
			if (!migRes)
			{
				LOG_ERROR("[storage] Database schema migration failed target_version={} error='{}'",
					targetVersion, migRes.message);
			}
			return migRes;
		};

		if (currentVersion < 1)
		{
			result = runMigration(1, [this](IDatabase& d) { return MigrateToV1(d); });
			if (!result) return result;
		}

		if (currentVersion < 2)
		{
			result = runMigration(2, [this](IDatabase& d) { return MigrateToV2(d); });
			if (!result) return result;
		}

		if (currentVersion < 3)
		{
			result = runMigration(3, [this](IDatabase& d) { return MigrateToV3(d); });
			if (!result) return result;
		}

		if (currentVersion < 4)
		{
			result = runMigration(4, [this](IDatabase& d) { return MigrateToV4(d); });
			if (!result) return result;
		}

		if (currentVersion < 5)
		{
			result = runMigration(5, [this](IDatabase& d) { return MigrateToV5(d); });
			if (!result) return result;
		}

		if (startVersion != CURRENT_DB_SCHEMA_VERSION)
		{
			LOG_INFO("[storage] Database schema migrated from_version={} to_version={}",
				startVersion, CURRENT_DB_SCHEMA_VERSION);
		}
		else
		{
			LOG_DEBUG("[storage] Database schema up to date version={}", currentVersion);
		}

		return DatabaseResult::Ok();
	}

	Expected<uint16_t, DatabaseResult> SchemaManager::GetCurrentVersion(IDatabase& db)
	{
		std::unique_ptr<Statement> stmt;
		auto res = db.Prepare("SELECT COALESCE(MAX(version), 0) FROM schema_version;", stmt);
		if (!res)
		{
			return res;
		}

		auto step = stmt->Execute();
		if (step != StepResult::ROW)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::STEP_FAILED,
				"Failed to read schema_version table");
		}

		uint32_t version = stmt->GetInt32(0);
		stmt.reset();

		if (version > std::numeric_limits<uint16_t>::max())
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::STEP_FAILED,
				"schema_version out of uint16_t range");
		}

		return static_cast<uint16_t>(version);
	}

	DatabaseResult SchemaManager::EnsureVersionTableBootstrap(IDatabase& db, uint16_t& outVersion)
	{
		bool hasSchemaVersion = false;
		bool hasOtherTables = false;

		{
			std::unique_ptr<Statement> stmt;
			auto res = db.Prepare(
				"SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%';",
				stmt);
			if (!res)
			{
				return res;
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				std::string tableName = stmt->GetText(0);
				if (tableName == "schema_version")
				{
					hasSchemaVersion = true;
				}
				else
				{
					hasOtherTables = true;
				}
			}
			stmt.reset();

			if (step == StepResult::ERROR)
			{
				return DatabaseResult::Failure(
					DatabaseStatus::FAILED,
					DatabaseError::STEP_FAILED,
					"Failed to inspect sqlite_master tables");
			}
		}

		if (!hasSchemaVersion)
		{
			if (hasOtherTables)
			{
				return DatabaseResult::Failure(
					DatabaseStatus::FAILED,
					DatabaseError::STEP_FAILED,
					"Existing database missing schema_version table");
			}

			constexpr auto SchemaVersionSql = R"sql(
				CREATE TABLE IF NOT EXISTS schema_version (
					version     INTEGER PRIMARY KEY,
					description TEXT NOT NULL,
					applied_at  INTEGER NOT NULL
				);
			)sql";

			auto res = db.Execute(SchemaVersionSql);
			if (!res)
			{
				return res;
			}

			outVersion = 0;
			return DatabaseResult::Ok();
		}

		auto ver = GetCurrentVersion(db);
		if (!ver.HasValue())
		{
			return ver.Error();
		}

		if (ver.Value() == 0 && hasOtherTables)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::STEP_FAILED,
				"Corrupted database: empty schema_version with existing tables");
		}

		outVersion = ver.Value();
		return DatabaseResult::Ok();
	}

	DatabaseResult SchemaManager::MigrateToV1(IDatabase& db)
	{
		auto res = db.BeginTransaction();
		if (!res)
		{
			return res;
		}

		auto fail = [&db](const DatabaseResult& err)
			{
				db.Rollback();
				return err;
			};

		constexpr auto AppStateSql = R"sql(
			CREATE TABLE IF NOT EXISTS app_state (
				key   TEXT PRIMARY KEY,
				value TEXT NOT NULL
			);
		)sql";
		if (!(res = db.Execute(AppStateSql))) return fail(res);

		constexpr auto ProcessesSql = R"sql(
			CREATE TABLE IF NOT EXISTS processes (
				process_id  INTEGER PRIMARY KEY AUTOINCREMENT,
				pid         INTEGER NOT NULL,
				start_time  INTEGER NOT NULL,
				end_time    INTEGER,
				name        TEXT NOT NULL,
				exe_path    TEXT NOT NULL DEFAULT '',

				UNIQUE(pid, start_time)
			);
		)sql";
		if (!(res = db.Execute(ProcessesSql))) return fail(res);

		constexpr auto FlowsV1Sql = R"sql(
			CREATE TABLE IF NOT EXISTS flows (
				flow_id          INTEGER PRIMARY KEY AUTOINCREMENT,
				process_id       INTEGER NOT NULL,

				protocol         INTEGER NOT NULL
					CHECK(protocol IN (6, 17)),

				local_address    TEXT NOT NULL,
				local_port       INTEGER NOT NULL,
				remote_address   TEXT NOT NULL,
				remote_port      INTEGER NOT NULL,

				upload_bytes     INTEGER NOT NULL DEFAULT 0,
				download_bytes   INTEGER NOT NULL DEFAULT 0,
				upload_packets   INTEGER NOT NULL DEFAULT 0,
				download_packets INTEGER NOT NULL DEFAULT 0,

				first_seen       INTEGER NOT NULL,
				last_seen        INTEGER NOT NULL,

				state            TEXT NOT NULL DEFAULT 'ACTIVE'
					CHECK(state IN ('ACTIVE', 'IDLE', 'CLOSED')),

				close_reason     TEXT NOT NULL DEFAULT 'NOT_CLOSED'
					CHECK(close_reason IN (
						'NOT_CLOSED', 'TCP_FIN', 'TCP_RESET',
						'CONNECTION_REFUSED', 'TCP_TIMEOUT',
						'PROCESS_EXITED', 'IDLE_TIMEOUT',
						'KERNEL_ERROR', 'CAPTURE_STOPPED', 'UNKNOWN'
					)),

				FOREIGN KEY(process_id) REFERENCES processes(process_id),
				UNIQUE(process_id, protocol, local_address, local_port,
				       remote_address, remote_port)
			);
		)sql";
		if (!(res = db.Execute(FlowsV1Sql))) return fail(res);

		constexpr auto BandwidthHourlySql = R"sql(
			CREATE TABLE IF NOT EXISTS bandwidth_hourly (
				id              INTEGER PRIMARY KEY AUTOINCREMENT,
				process_id      INTEGER NOT NULL,
				hour_timestamp  INTEGER NOT NULL,

				upload_bytes    INTEGER NOT NULL DEFAULT 0,
				download_bytes  INTEGER NOT NULL DEFAULT 0,
				flow_count      INTEGER NOT NULL DEFAULT 0,

				FOREIGN KEY(process_id) REFERENCES processes(process_id),
				UNIQUE(process_id, hour_timestamp)
			);
		)sql";
		if (!(res = db.Execute(BandwidthHourlySql))) return fail(res);

		constexpr auto BandwidthDailySql = R"sql(
			CREATE TABLE IF NOT EXISTS bandwidth_daily (
				id              INTEGER PRIMARY KEY AUTOINCREMENT,
				process_id      INTEGER NOT NULL,
				day_timestamp   INTEGER NOT NULL,

				upload_bytes    INTEGER NOT NULL DEFAULT 0,
				download_bytes  INTEGER NOT NULL DEFAULT 0,
				flow_count      INTEGER NOT NULL DEFAULT 0,

				FOREIGN KEY(process_id) REFERENCES processes(process_id),
				UNIQUE(process_id, day_timestamp)
			);
		)sql";
		if (!(res = db.Execute(BandwidthDailySql))) return fail(res);

		constexpr auto IndexesV1Sql = R"sql(
			CREATE INDEX IF NOT EXISTS idx_processes_pid
				ON processes(pid);

			CREATE INDEX IF NOT EXISTS idx_flows_active
				ON flows(state) WHERE state != 'CLOSED';

			CREATE INDEX IF NOT EXISTS idx_flows_process_id
				ON flows(process_id);

			CREATE INDEX IF NOT EXISTS idx_flows_last_seen
				ON flows(last_seen);

			CREATE INDEX IF NOT EXISTS idx_flows_closed_time
				ON flows(last_seen) WHERE state = 'CLOSED';

			CREATE INDEX IF NOT EXISTS idx_bandwidth_hourly_time
				ON bandwidth_hourly(hour_timestamp);

			CREATE INDEX IF NOT EXISTS idx_bandwidth_daily_time
				ON bandwidth_daily(day_timestamp);
		)sql";
		if (!(res = db.Execute(IndexesV1Sql))) return fail(res);

		constexpr auto InsertV1Sql = R"sql(
			INSERT OR IGNORE INTO schema_version (version, description, applied_at)
			VALUES (1, 'Initial schema with process_id FK, CHECK constraints, bandwidth tables', strftime('%s','now') * 1000);
		)sql";
		if (!(res = db.Execute(InsertV1Sql))) return fail(res);

		res = db.Commit();
		if (!res) return fail(res);
		return DatabaseResult::Ok();
	}

	DatabaseResult SchemaManager::MigrateToV2(IDatabase& db)
	{
		auto res = db.BeginTransaction();
		if (!res)
		{
			return res;
		}

		auto fail = [&db](const DatabaseResult& err)
			{
				db.Rollback();
				return err;
			};

		bool hasInterfaceName = false;
		bool hasRemoteHostname = false;

		{
			std::unique_ptr<Statement> stmt;
			if (!(res = db.Prepare("PRAGMA table_info(flows);", stmt)))
			{
				return fail(res);
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				std::string colName = stmt->GetText(1);
				if (colName == "interface_name")
				{
					hasInterfaceName = true;
				}
				else if (colName == "remote_hostname")
				{
					hasRemoteHostname = true;
				}
			}
			stmt.reset();

			if (step == StepResult::ERROR)
			{
				return fail(DatabaseResult::Failure(
					DatabaseStatus::FAILED,
					DatabaseError::STEP_FAILED,
					"Failed inspecting flows columns for v2 migration"));
			}
		}

		if (!hasInterfaceName)
		{
			if (!(res = db.Execute("ALTER TABLE flows ADD COLUMN interface_name TEXT DEFAULT NULL;")))
			{
				return fail(res);
			}
		}

		if (!hasRemoteHostname)
		{
			if (!(res = db.Execute("ALTER TABLE flows ADD COLUMN remote_hostname TEXT;")))
			{
				return fail(res);
			}
		}

		constexpr auto BwIfaceHourlySql = R"sql(
			CREATE TABLE IF NOT EXISTS bandwidth_interface_hourly (
				id              INTEGER PRIMARY KEY AUTOINCREMENT,
				interface_name  TEXT    NOT NULL,
				hour_timestamp  INTEGER NOT NULL,
				tx_bytes        INTEGER NOT NULL DEFAULT 0,
				rx_bytes        INTEGER NOT NULL DEFAULT 0,
				tx_packets      INTEGER NOT NULL DEFAULT 0,
				rx_packets      INTEGER NOT NULL DEFAULT 0,
				UNIQUE(interface_name, hour_timestamp)
			);
		)sql";
		if (!(res = db.Execute(BwIfaceHourlySql))) return fail(res);

		constexpr auto BwIfaceDailySql = R"sql(
			CREATE TABLE IF NOT EXISTS bandwidth_interface_daily (
				id              INTEGER PRIMARY KEY AUTOINCREMENT,
				interface_name  TEXT    NOT NULL,
				day_timestamp   INTEGER NOT NULL,
				tx_bytes        INTEGER NOT NULL DEFAULT 0,
				rx_bytes        INTEGER NOT NULL DEFAULT 0,
				tx_packets      INTEGER NOT NULL DEFAULT 0,
				rx_packets      INTEGER NOT NULL DEFAULT 0,
				UNIQUE(interface_name, day_timestamp)
			);
		)sql";
		if (!(res = db.Execute(BwIfaceDailySql))) return fail(res);

		constexpr auto BwIfaceIndexesSql = R"sql(
			CREATE INDEX IF NOT EXISTS idx_bw_iface_hourly_time
				ON bandwidth_interface_hourly(hour_timestamp);

			CREATE INDEX IF NOT EXISTS idx_bw_iface_daily_time
				ON bandwidth_interface_daily(day_timestamp);
		)sql";
		if (!(res = db.Execute(BwIfaceIndexesSql))) return fail(res);

		constexpr auto InsertV2Sql = R"sql(
			INSERT OR IGNORE INTO schema_version (version, description, applied_at)
			VALUES (2, 'Interface monitoring: interface_name on flows, bandwidth_interface tables',
					strftime('%s','now') * 1000);
		)sql";
		if (!(res = db.Execute(InsertV2Sql))) return fail(res);

		res = db.Commit();
		if (!res) return fail(res);
		return DatabaseResult::Ok();
	}

	DatabaseResult SchemaManager::MigrateToV3(IDatabase& db)
	{
		auto res = db.BeginTransaction();
		if (!res)
		{
			return res;
		}

		auto fail = [&db](const DatabaseResult& err)
			{
				db.Rollback();
				return err;
			};

		constexpr auto FlowsV3NewSql = R"sql(
			CREATE TABLE flows_new (
				flow_id          INTEGER PRIMARY KEY AUTOINCREMENT,
				process_id       INTEGER NOT NULL,

				protocol         INTEGER NOT NULL
					CHECK(protocol IN (6, 17)),

				interface_name   TEXT DEFAULT NULL,

				local_address    TEXT NOT NULL,
				local_port       INTEGER NOT NULL,
				remote_address   TEXT NOT NULL,
				remote_port      INTEGER NOT NULL,

				remote_hostname  TEXT,

				upload_bytes     INTEGER NOT NULL DEFAULT 0,
				download_bytes   INTEGER NOT NULL DEFAULT 0,
				upload_packets   INTEGER NOT NULL DEFAULT 0,
				download_packets INTEGER NOT NULL DEFAULT 0,

				first_seen       INTEGER NOT NULL,
				last_seen        INTEGER NOT NULL,

				state            TEXT NOT NULL DEFAULT 'ACTIVE'
					CHECK(state IN ('ACTIVE', 'IDLE', 'CLOSED')),

				close_reason     TEXT NOT NULL DEFAULT 'NOT_CLOSED'
					CHECK(close_reason IN (
						'NOT_CLOSED', 'TCP_FIN', 'TCP_RESET',
						'CONNECTION_REFUSED', 'TCP_TIMEOUT',
						'PROCESS_EXITED', 'IDLE_TIMEOUT',
						'KERNEL_ERROR', 'CAPTURE_STOPPED', 'UNKNOWN',
						'DAEMON_RESTARTED'
					)),

				FOREIGN KEY(process_id) REFERENCES processes(process_id),
				UNIQUE(process_id, protocol, local_address, local_port,
				       remote_address, remote_port)
			);
		)sql";
		if (!(res = db.Execute(FlowsV3NewSql))) return fail(res);

		constexpr auto CopyFlowsSql = R"sql(
			INSERT INTO flows_new (
				flow_id, process_id, protocol, interface_name,
				local_address, local_port, remote_address, remote_port,
				remote_hostname, upload_bytes, download_bytes,
				upload_packets, download_packets, first_seen, last_seen,
				state, close_reason
			)
			SELECT
				flow_id, process_id, protocol, interface_name,
				local_address, local_port, remote_address, remote_port,
				remote_hostname, upload_bytes, download_bytes,
				upload_packets, download_packets, first_seen, last_seen,
				state, close_reason
			FROM flows;
		)sql";
		if (!(res = db.Execute(CopyFlowsSql))) return fail(res);

		if (!(res = db.Execute("DROP TABLE flows;"))) return fail(res);
		if (!(res = db.Execute("ALTER TABLE flows_new RENAME TO flows;"))) return fail(res);

		constexpr auto FlowIndexesSql = R"sql(
			CREATE INDEX IF NOT EXISTS idx_flows_active
				ON flows(state) WHERE state != 'CLOSED';

			CREATE INDEX IF NOT EXISTS idx_flows_process_id
				ON flows(process_id);

			CREATE INDEX IF NOT EXISTS idx_flows_last_seen
				ON flows(last_seen);

			CREATE INDEX IF NOT EXISTS idx_flows_closed_time
				ON flows(last_seen) WHERE state = 'CLOSED';
		)sql";
		if (!(res = db.Execute(FlowIndexesSql))) return fail(res);

		constexpr auto InsertV3Sql = R"sql(
			INSERT OR IGNORE INTO schema_version (version, description, applied_at)
			VALUES (3, 'Add DAEMON_RESTARTED close_reason and explicit migration ordering',
					strftime('%s','now') * 1000);
		)sql";
		if (!(res = db.Execute(InsertV3Sql))) return fail(res);

		res = db.Commit();
		if (!res) return fail(res);
		return DatabaseResult::Ok();
	}

	DatabaseResult SchemaManager::MigrateToV4(IDatabase& db)
	{
		auto res = db.BeginTransaction();
		if (!res)
		{
			return res;
		}

		auto fail = [&db](const DatabaseResult& err)
			{
				db.Rollback();
				return err;
			};

		bool hasParentPid = false;
		bool hasParentStartTime = false;

		{
			std::unique_ptr<Statement> stmt;
			if (!(res = db.Prepare("PRAGMA table_info(processes);", stmt)))
			{
				return fail(res);
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				std::string colName = stmt->GetText(1);
				if (colName == "parent_pid")
				{
					hasParentPid = true;
				}
				else if (colName == "parent_start_time")
				{
					hasParentStartTime = true;
				}
			}
			stmt.reset();

			if (step == StepResult::ERROR)
			{
				return fail(DatabaseResult::Failure(
					DatabaseStatus::FAILED,
					DatabaseError::STEP_FAILED,
					"Failed inspecting processes columns for v4 migration"));
			}
		}

		if (!hasParentPid)
		{
			if (!(res = db.Execute("ALTER TABLE processes ADD COLUMN parent_pid INTEGER DEFAULT NULL;")))
			{
				return fail(res);
			}
		}

		if (!hasParentStartTime)
		{
			if (!(res = db.Execute("ALTER TABLE processes ADD COLUMN parent_start_time INTEGER DEFAULT NULL;")))
			{
				return fail(res);
			}
		}

		constexpr auto ParentIndexSql = R"sql(
			CREATE INDEX IF NOT EXISTS idx_processes_parent_identity
				ON processes(parent_pid, parent_start_time);
		)sql";
		if (!(res = db.Execute(ParentIndexSql))) return fail(res);

		constexpr auto InsertV4Sql = R"sql(
			INSERT OR IGNORE INTO schema_version (version, description, applied_at)
			VALUES (4, 'Add process hierarchy parent identity (parent_pid, parent_start_time)',
					strftime('%s','now') * 1000);
		)sql";
		if (!(res = db.Execute(InsertV4Sql))) return fail(res);

		res = db.Commit();
		if (!res) return fail(res);
		return DatabaseResult::Ok();
	}

	DatabaseResult SchemaManager::MigrateToV5(IDatabase& db)
	{
		auto res = db.BeginTransaction();
		if (!res)
		{
			return res;
		}

		auto fail = [&db](const DatabaseResult& err)
			{
				db.Rollback();
				return err;
			};

		bool hasUid = false;
		{
			std::unique_ptr<Statement> stmt;
			if (!(res = db.Prepare("PRAGMA table_info(processes);", stmt)))
			{
				return fail(res);
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				if (stmt->GetText(1) == "uid")
				{
					hasUid = true;
				}
			}
			stmt.reset();

			if (step == StepResult::ERROR)
			{
				return fail(DatabaseResult::Failure(
					DatabaseStatus::FAILED,
					DatabaseError::STEP_FAILED,
					"Failed inspecting processes columns for v5 migration"));
			}
		}

		if (!hasUid)
		{
			if (!(res = db.Execute("ALTER TABLE processes ADD COLUMN uid INTEGER;")))
			{
				return fail(res);
			}
		}

		constexpr auto UidIndexSql = R"sql(
			CREATE INDEX IF NOT EXISTS idx_processes_uid
				ON processes(uid);
		)sql";
		if (!(res = db.Execute(UidIndexSql))) return fail(res);

		constexpr auto InsertV5Sql = R"sql(
			INSERT OR IGNORE INTO schema_version (version, description, applied_at)
			VALUES (5, 'Add nullable process owner uid column and idx_processes_uid',
					strftime('%s','now') * 1000);
		)sql";
		if (!(res = db.Execute(InsertV5Sql))) return fail(res);

		res = db.Commit();
		if (!res) return fail(res);
		return DatabaseResult::Ok();
	}
}