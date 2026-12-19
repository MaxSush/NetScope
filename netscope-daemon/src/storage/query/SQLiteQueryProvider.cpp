#include "SQLiteQueryProvider.h"

#include <database/Statement.h>
#include <logger/Logger.h>
#include <schema/SchemaManager.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <memory>
#include <string_view>
#include <unordered_map>

namespace netscope::storage
{
	namespace
	{
		class ScopedReadTx
		{
		public:
			explicit ScopedReadTx(IDatabase& db)
				: m_db(db)
			{
			}

			~ScopedReadTx()
			{
				if (m_active)
				{
					m_db.Rollback();
				}
			}

			DatabaseResult Begin()
			{
				auto res = m_db.BeginTransaction();
				if (res)
				{
					m_active = true;
				}
				return res;
			}

			DatabaseResult Commit()
			{
				if (!m_active)
				{
					return DatabaseResult::Ok();
				}
				auto res = m_db.Commit();
				if (res)
				{
					m_active = false;
				}
				return res;
			}

		private:
			IDatabase& m_db;
			bool m_active = false;
		};

		query::TelemetryQueryError MakeError(
			query::TelemetryQueryErrorCode code,
			std::string message)
		{
			return query::TelemetryQueryError{ code, std::move(message) };
		}

		template <typename UInt>
		std::optional<UInt> ParseStrictUnsigned(std::string_view sv)
		{
			if (sv.empty())
			{
				return std::nullopt;
			}
			UInt value = 0;
			auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value, 10);
			if (ec != std::errc{} || ptr != sv.data() + sv.size())
			{
				return std::nullopt;
			}
			return value;
		}

		std::optional<uint32_t> ToU32(int64_t raw)
		{
			if (raw < 0 || raw > static_cast<int64_t>(std::numeric_limits<uint32_t>::max()))
			{
				return std::nullopt;
			}
			return static_cast<uint32_t>(raw);
		}

		std::optional<uint16_t> ToU16(int64_t raw)
		{
			if (raw < 0 || raw > static_cast<int64_t>(std::numeric_limits<uint16_t>::max()))
			{
				return std::nullopt;
			}
			return static_cast<uint16_t>(raw);
		}

		std::optional<uint64_t> ToU64(int64_t raw)
		{
			if (raw < 0)
			{
				return std::nullopt;
			}
			return static_cast<uint64_t>(raw);
		}

		Expected<bool, query::TelemetryQueryError> VerifySchemaVersion(IDatabase& db)
		{
			std::unique_ptr<Statement> stmt;
			auto res = db.Prepare("SELECT COALESCE(MAX(version), 0) FROM schema_version;", stmt);
			if (!res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}
			if (stmt->Execute() != StepResult::ROW)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed reading schema_version");
			}
			const int64_t version = static_cast<int64_t>(stmt->GetInt64(0));
			if (version != SchemaManager::CURRENT_DB_SCHEMA_VERSION)
			{
				return MakeError(
					query::TelemetryQueryErrorCode::QUERY_FAILED,
					"Unsupported schema version: " + std::to_string(version));
			}
			return true;
		}

		Expected<query::PersistedFlowRecord, query::TelemetryQueryError> ReadFlowRow(Statement& stmt)
		{
			query::PersistedFlowRecord rec{};
			rec.dbFlowId = static_cast<int64_t>(stmt.GetInt64(0));

			auto pid = ToU32(static_cast<int64_t>(stmt.GetInt64(1)));
			auto startTime = ToU64(static_cast<int64_t>(stmt.GetInt64(2)));
			if (!pid || !startTime)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid process identity in flows row");
			}
			rec.pid = *pid;
			rec.processStartTime = *startTime;

			if (!stmt.IsNull(3))
			{
				auto uid = ToU32(static_cast<int64_t>(stmt.GetInt64(3)));
				if (!uid)
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid uid in flows row");
				}
				rec.uid = *uid;
			}

			auto proto = ToU16(static_cast<int64_t>(stmt.GetInt64(4)));
			if (!proto || *proto > std::numeric_limits<uint8_t>::max())
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid protocol in flows row");
			}
			rec.protocol = flow::ToProtocol(static_cast<uint8_t>(*proto));

			if (!stmt.IsNull(5))
			{
				rec.interfaceName = stmt.GetText(5);
			}

			auto localIp = flow::IPAddress::FromString(stmt.GetText(6));
			auto localPort = ToU16(static_cast<int64_t>(stmt.GetInt64(7)));
			auto remoteIp = flow::IPAddress::FromString(stmt.GetText(8));
			auto remotePort = ToU16(static_cast<int64_t>(stmt.GetInt64(9)));
			if (!localIp || !localPort || !remoteIp || !remotePort)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid endpoint in flows row");
			}
			rec.local = flow::Endpoint{ *localIp, *localPort };
			rec.remote = flow::Endpoint{ *remoteIp, *remotePort };

			if (!stmt.IsNull(10))
			{
				rec.remoteHostname = stmt.GetText(10);
			}

			auto upBytes = ToU64(static_cast<int64_t>(stmt.GetInt64(11)));
			auto downBytes = ToU64(static_cast<int64_t>(stmt.GetInt64(12)));
			auto upPkts = ToU64(static_cast<int64_t>(stmt.GetInt64(13)));
			auto downPkts = ToU64(static_cast<int64_t>(stmt.GetInt64(14)));
			auto firstSeen = ToU64(static_cast<int64_t>(stmt.GetInt64(15)));
			auto lastSeen = ToU64(static_cast<int64_t>(stmt.GetInt64(16)));
			if (!upBytes || !downBytes || !upPkts || !downPkts || !firstSeen || !lastSeen)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid counter or timestamp in flows row");
			}
			rec.uploadBytes = *upBytes;
			rec.downloadBytes = *downBytes;
			rec.uploadPackets = *upPkts;
			rec.downloadPackets = *downPkts;
			rec.firstSeenMs = *firstSeen;
			rec.lastSeenMs = *lastSeen;

			auto state = flow::FromFlowStateString(stmt.GetText(17));
			auto closeReason = FromCloseReasonString(stmt.GetText(18));
			if (!state || !closeReason)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid flow state or close_reason in flows row");
			}
			rec.state = *state;
			rec.closeReason = *closeReason;

			return rec;
		}

		Expected<std::vector<query::ProcessBandwidthRecord>, query::TelemetryQueryError> QueryProcessRollups(
			IDatabase& db,
			const char* sql,
			int64_t sinceMs,
			uint32_t limit,
			std::optional<uint32_t> uidFilter)
		{
			std::vector<query::ProcessBandwidthRecord> out;
			if (limit == 0)
			{
				return out;
			}

			std::unique_ptr<Statement> stmt;
			auto res = db.Prepare(sql, stmt);
			if (!res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}

			if (!(res = stmt->Bind(1, sinceMs)))
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}

			int limitIdx = 2;
			if (uidFilter.has_value())
			{
				if (!(res = stmt->Bind(2, static_cast<int64_t>(*uidFilter))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
				limitIdx = 3;
			}
			if (!(res = stmt->Bind(limitIdx, static_cast<int64_t>(limit))))
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				query::ProcessBandwidthRecord rec{};
				rec.dbProcessId = static_cast<int64_t>(stmt->GetInt64(0));
				if (!stmt->IsNull(1) && !stmt->IsNull(2))
				{
					auto pid = ToU32(static_cast<int64_t>(stmt->GetInt64(1)));
					auto start = ToU64(static_cast<int64_t>(stmt->GetInt64(2)));
					if (!pid || !start)
					{
						return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid process key in bandwidth rollup");
					}
					rec.pid = *pid;
					rec.processStartTime = *start;
				}
				if (!stmt->IsNull(3))
				{
					auto uid = ToU32(static_cast<int64_t>(stmt->GetInt64(3)));
					if (!uid)
					{
						return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid uid in bandwidth rollup");
					}
					rec.uid = *uid;
				}
				if (!stmt->IsNull(4))
				{
					rec.processName = stmt->GetText(4);
				}
				rec.bucketTimestampMs = static_cast<int64_t>(stmt->GetInt64(5));

				auto up = ToU64(static_cast<int64_t>(stmt->GetInt64(6)));
				auto down = ToU64(static_cast<int64_t>(stmt->GetInt64(7)));
				auto flows = ToU64(static_cast<int64_t>(stmt->GetInt64(8)));
				if (!up || !down || !flows)
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid counters in process bandwidth rollup");
				}
				rec.uploadBytes = *up;
				rec.downloadBytes = *down;
				rec.flowCount = *flows;
				out.push_back(std::move(rec));
			}
			if (step == StepResult::ERROR)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed iterating process bandwidth rollups");
			}
			return out;
		}

		Expected<std::vector<query::InterfaceBandwidthRecord>, query::TelemetryQueryError> QueryInterfaceRollups(
			IDatabase& db,
			const char* sql,
			int64_t sinceMs,
			uint32_t limit)
		{
			std::vector<query::InterfaceBandwidthRecord> out;
			if (limit == 0)
			{
				return out;
			}

			std::unique_ptr<Statement> stmt;
			auto res = db.Prepare(sql, stmt);
			if (!res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}
			if (!(res = stmt->Bind(1, sinceMs)) || !(res = stmt->Bind(2, static_cast<int64_t>(limit))))
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				query::InterfaceBandwidthRecord rec{};
				rec.interfaceName = stmt->GetText(0);
				rec.bucketTimestampMs = static_cast<int64_t>(stmt->GetInt64(1));

				auto txB = ToU64(static_cast<int64_t>(stmt->GetInt64(2)));
				auto rxB = ToU64(static_cast<int64_t>(stmt->GetInt64(3)));
				auto txP = ToU64(static_cast<int64_t>(stmt->GetInt64(4)));
				auto rxP = ToU64(static_cast<int64_t>(stmt->GetInt64(5)));
				if (!txB || !rxB || !txP || !rxP)
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid counters in interface bandwidth rollup");
				}
				rec.txBytes = *txB;
				rec.rxBytes = *rxB;
				rec.txPackets = *txP;
				rec.rxPackets = *rxP;
				out.push_back(std::move(rec));
			}
			if (step == StepResult::ERROR)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed iterating interface bandwidth rollups");
			}
			return out;
		}
	}

	SQLiteQueryProvider::~SQLiteQueryProvider()
	{
		Close();
	}

	DatabaseResult SQLiteQueryProvider::Open(const std::string& dbPath)
	{
		std::lock_guard lock(m_mutex);
		auto res = m_db.OpenReadOnly(dbPath);
		if (res)
		{
			LOG_INFO("[storage] Opened read-only query provider path='{}'", dbPath);
		}
		return res;
	}

	void SQLiteQueryProvider::Close()
	{
		std::lock_guard lock(m_mutex);
		if (m_db.IsOpen())
		{
			m_db.Close();
			LOG_DEBUG("[storage] Closed read-only query provider");
		}
	}

	bool SQLiteQueryProvider::IsOpen() const
	{
		std::lock_guard lock(m_mutex);
		return m_db.IsOpen();
	}

	Expected<query::SnapshotData, query::TelemetryQueryError> SQLiteQueryProvider::QuerySnapshot(
		std::optional<uint32_t> uidFilter)
	{
		std::lock_guard lock(m_mutex);
		if (!m_db.IsOpen())
		{
			return MakeError(query::TelemetryQueryErrorCode::UNAVAILABLE, "Read-only storage connection is closed");
		}

		ScopedReadTx tx(m_db);
		if (auto res = tx.Begin(); !res)
		{
			return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
		}

		auto verCheck = VerifySchemaVersion(m_db);
		if (!verCheck.HasValue())
		{
			return verCheck.Error();
		}

		std::unordered_map<std::string, std::string> appState;
		{
			std::unique_ptr<Statement> stmt;
			if (auto res = m_db.Prepare("SELECT key, value FROM app_state;", stmt); !res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}
			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				appState.emplace(stmt->GetText(0), stmt->GetText(1));
			}
			if (step == StepResult::ERROR)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed reading app_state");
			}
		}

		auto instIt = appState.find("instance_id");
		if (instIt == appState.end())
		{
			return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Missing app_state instance_id");
		}
		auto instanceId = ParseStrictUnsigned<uint64_t>(instIt->second);
		if (!instanceId)
		{
			return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid app_state instance_id");
		}

		query::SnapshotData snap{};
		snap.instanceId = *instanceId;

		if (auto it = appState.find("committed_watermark"); it != appState.end())
		{
			auto wm = ParseStrictUnsigned<uint64_t>(it->second);
			if (!wm)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid committed_watermark");
			}
			snap.committedWatermark = *wm;
		}
		if (auto it = appState.find("daemon_pid"); it != appState.end())
		{
			auto pid = ParseStrictUnsigned<uint32_t>(it->second);
			if (!pid)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid daemon_pid");
			}
			snap.daemonPid = *pid;
		}
		if (auto it = appState.find("started_at"); it != appState.end())
		{
			auto started = ParseStrictUnsigned<uint64_t>(it->second);
			if (!started)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid started_at");
			}
			snap.startedAtMs = *started;
		}

		// Processes (uid-filtered + parent-redacted when non-admin)
		{
			constexpr auto AdminProcsSql = R"sql(
				WITH RECURSIVE active_procs(
					process_id, pid, start_time, end_time, name, exe_path,
					parent_pid, parent_start_time, uid, depth
				) AS (
					SELECT
						process_id, pid, start_time, end_time, name, exe_path,
						parent_pid, parent_start_time, uid, 0
					FROM processes
					WHERE end_time IS NULL
					   OR process_id IN (SELECT DISTINCT process_id FROM flows WHERE state != 'CLOSED')
					UNION ALL
					SELECT
						p.process_id, p.pid, p.start_time, p.end_time, p.name, p.exe_path,
						p.parent_pid, p.parent_start_time, p.uid, a.depth + 1
					FROM processes p
					INNER JOIN active_procs a
					   ON p.pid = a.parent_pid AND p.start_time = a.parent_start_time
					WHERE a.depth < 8
				)
				SELECT DISTINCT
					pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid
				FROM active_procs
				ORDER BY start_time ASC, pid ASC
				LIMIT ?1;
			)sql";

			constexpr auto UserProcsSql = R"sql(
				WITH RECURSIVE active_procs(
					process_id, pid, start_time, end_time, name, exe_path,
					parent_pid, parent_start_time, uid, depth
				) AS (
					SELECT
						process_id, pid, start_time, end_time, name, exe_path,
						parent_pid, parent_start_time, uid, 0
					FROM processes
					WHERE uid = ?1
					  AND (end_time IS NULL
						   OR process_id IN (SELECT DISTINCT process_id FROM flows WHERE state != 'CLOSED'))
					UNION ALL
					SELECT
						p.process_id, p.pid, p.start_time, p.end_time, p.name, p.exe_path,
						p.parent_pid, p.parent_start_time, p.uid, a.depth + 1
					FROM processes p
					INNER JOIN active_procs a
					   ON p.pid = a.parent_pid AND p.start_time = a.parent_start_time
					WHERE a.depth < 8 AND p.uid = ?1
				)
				SELECT DISTINCT
					a.pid, a.start_time, a.end_time, a.name, a.exe_path,
					CASE WHEN par.process_id IS NOT NULL THEN a.parent_pid ELSE NULL END,
					CASE WHEN par.process_id IS NOT NULL THEN a.parent_start_time ELSE NULL END,
					a.uid
				FROM active_procs a
				LEFT JOIN processes par
				   ON par.pid = a.parent_pid
				  AND par.start_time = a.parent_start_time
				  AND par.uid = ?1
				ORDER BY a.start_time ASC, a.pid ASC
				LIMIT ?2;
			)sql";

			std::unique_ptr<Statement> stmt;
			auto res = m_db.Prepare(uidFilter.has_value() ? UserProcsSql : AdminProcsSql, stmt);
			if (!res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}

			if (uidFilter.has_value())
			{
				if (!(res = stmt->Bind(1, static_cast<int64_t>(*uidFilter))) ||
					!(res = stmt->Bind(2, static_cast<int64_t>(kMaxSnapshotRows))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
			}
			else
			{
				if (!(res = stmt->Bind(1, static_cast<int64_t>(kMaxSnapshotRows))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				auto pid = ToU32(static_cast<int64_t>(stmt->GetInt64(0)));
				auto startTime = ToU64(static_cast<int64_t>(stmt->GetInt64(1)));
				if (!pid || !startTime)
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid process identity in snapshot");
				}

				process::ProcessInfo info{};
				info.pid = *pid;
				info.start_time = *startTime;
				if (!stmt->IsNull(2))
				{
					info.end_time = static_cast<int64_t>(stmt->GetInt64(2));
				}
				info.name = stmt->GetText(3);
				info.exe_path = stmt->GetText(4);
				if (!stmt->IsNull(5) && !stmt->IsNull(6))
				{
					auto ppid = ToU32(static_cast<int64_t>(stmt->GetInt64(5)));
					auto pstart = ToU64(static_cast<int64_t>(stmt->GetInt64(6)));
					if (!ppid || !pstart)
					{
						return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid parent identity in snapshot");
					}
					info.parent_pid = *ppid;
					info.parent_start_time = *pstart;
				}
				if (!stmt->IsNull(7))
				{
					auto uid = ToU32(static_cast<int64_t>(stmt->GetInt64(7)));
					if (!uid)
					{
						return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Invalid process uid in snapshot");
					}
					info.uid = *uid;
				}
				snap.processes.push_back(std::move(info));
			}
			if (step == StepResult::ERROR)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed reading snapshot processes");
			}
		}

		// Active / Idle flows
		{
			constexpr auto AdminFlowsSql = R"sql(
				SELECT
					f.flow_id,
					p.pid, p.start_time, p.uid,
					f.protocol, f.interface_name,
					f.local_address, f.local_port,
					f.remote_address, f.remote_port,
					f.remote_hostname,
					f.upload_bytes, f.download_bytes,
					f.upload_packets, f.download_packets,
					f.first_seen, f.last_seen,
					f.state, f.close_reason
				FROM flows f
				INNER JOIN processes p ON f.process_id = p.process_id
				WHERE f.state != 'CLOSED'
				ORDER BY f.last_seen DESC
				LIMIT ?1;
			)sql";

			constexpr auto UserFlowsSql = R"sql(
				SELECT
					f.flow_id,
					p.pid, p.start_time, p.uid,
					f.protocol, f.interface_name,
					f.local_address, f.local_port,
					f.remote_address, f.remote_port,
					f.remote_hostname,
					f.upload_bytes, f.download_bytes,
					f.upload_packets, f.download_packets,
					f.first_seen, f.last_seen,
					f.state, f.close_reason
				FROM flows f
				INNER JOIN processes p ON f.process_id = p.process_id
				WHERE f.state != 'CLOSED' AND p.uid = ?1
				ORDER BY f.last_seen DESC
				LIMIT ?2;
			)sql";

			std::unique_ptr<Statement> stmt;
			auto res = m_db.Prepare(uidFilter.has_value() ? UserFlowsSql : AdminFlowsSql, stmt);
			if (!res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}

			if (uidFilter.has_value())
			{
				if (!(res = stmt->Bind(1, static_cast<int64_t>(*uidFilter))) ||
					!(res = stmt->Bind(2, static_cast<int64_t>(kMaxSnapshotRows))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
			}
			else
			{
				if (!(res = stmt->Bind(1, static_cast<int64_t>(kMaxSnapshotRows))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				auto rowRes = ReadFlowRow(*stmt);
				if (!rowRes.HasValue())
				{
					return rowRes.Error();
				}
				snap.activeFlows.push_back(std::move(rowRes.Value()));
			}
			if (step == StepResult::ERROR)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed reading snapshot flows");
			}
		}

		if (auto res = tx.Commit(); !res)
		{
			return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
		}

		LOG_DEBUG("[storage] Completed snapshot query uid_filtered={} processes={} active_flows={}",
			uidFilter.has_value(), snap.processes.size(), snap.activeFlows.size());
		return snap;
	}

	Expected<query::HistoryData, query::TelemetryQueryError> SQLiteQueryProvider::QueryHistory(
		std::optional<uint32_t> uidFilter,
		const query::HistoryQuery& query)
	{
		std::lock_guard lock(m_mutex);
		if (!m_db.IsOpen())
		{
			return MakeError(query::TelemetryQueryErrorCode::UNAVAILABLE, "Read-only storage connection is closed");
		}

		ScopedReadTx tx(m_db);
		if (auto res = tx.Begin(); !res)
		{
			return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
		}

		auto verCheck = VerifySchemaVersion(m_db);
		if (!verCheck.HasValue())
		{
			return verCheck.Error();
		}

		query::HistoryData out{};
		out.interfaceRollupsRestricted = uidFilter.has_value();

		const uint32_t closedLimit = std::min(query.closedFlowsLimit, kMaxHistoryLimit);
		const uint32_t procHourlyLimit = std::min(query.processHourlyLimit, kMaxHistoryLimit);
		const uint32_t procDailyLimit = std::min(query.processDailyLimit, kMaxHistoryLimit);
		const uint32_t ifaceHourlyLimit = std::min(query.interfaceHourlyLimit, kMaxHistoryLimit);
		const uint32_t ifaceDailyLimit = std::min(query.interfaceDailyLimit, kMaxHistoryLimit);

		if (closedLimit > 0)
		{
			constexpr auto AdminClosedSql = R"sql(
				SELECT
					f.flow_id,
					p.pid, p.start_time, p.uid,
					f.protocol, f.interface_name,
					f.local_address, f.local_port,
					f.remote_address, f.remote_port,
					f.remote_hostname,
					f.upload_bytes, f.download_bytes,
					f.upload_packets, f.download_packets,
					f.first_seen, f.last_seen,
					f.state, f.close_reason
				FROM flows f
				INNER JOIN processes p ON f.process_id = p.process_id
				WHERE f.state = 'CLOSED'
				ORDER BY f.last_seen DESC
				LIMIT ?1;
			)sql";

			constexpr auto UserClosedSql = R"sql(
				SELECT
					f.flow_id,
					p.pid, p.start_time, p.uid,
					f.protocol, f.interface_name,
					f.local_address, f.local_port,
					f.remote_address, f.remote_port,
					f.remote_hostname,
					f.upload_bytes, f.download_bytes,
					f.upload_packets, f.download_packets,
					f.first_seen, f.last_seen,
					f.state, f.close_reason
				FROM flows f
				INNER JOIN processes p ON f.process_id = p.process_id
				WHERE f.state = 'CLOSED' AND p.uid = ?1
				ORDER BY f.last_seen DESC
				LIMIT ?2;
			)sql";

			std::unique_ptr<Statement> stmt;
			auto res = m_db.Prepare(uidFilter.has_value() ? UserClosedSql : AdminClosedSql, stmt);
			if (!res)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
			}
			if (uidFilter.has_value())
			{
				if (!(res = stmt->Bind(1, static_cast<int64_t>(*uidFilter))) ||
					!(res = stmt->Bind(2, static_cast<int64_t>(closedLimit))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
			}
			else
			{
				if (!(res = stmt->Bind(1, static_cast<int64_t>(closedLimit))))
				{
					return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
				}
			}

			StepResult step = StepResult::DONE;
			while ((step = stmt->Execute()) == StepResult::ROW)
			{
				auto rowRes = ReadFlowRow(*stmt);
				if (!rowRes.HasValue())
				{
					return rowRes.Error();
				}
				out.closedFlows.push_back(std::move(rowRes.Value()));
			}
			if (step == StepResult::ERROR)
			{
				return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, "Failed reading closed flows history");
			}
		}

		{
			constexpr auto AdminProcHourlySql = R"sql(
				SELECT b.process_id, p.pid, p.start_time, p.uid, p.name,
				       b.hour_timestamp, b.upload_bytes, b.download_bytes, b.flow_count
				FROM bandwidth_hourly b
				LEFT JOIN processes p ON b.process_id = p.process_id
				WHERE b.hour_timestamp >= ?1
				ORDER BY b.hour_timestamp DESC, (b.upload_bytes + b.download_bytes) DESC
				LIMIT ?2;
			)sql";
			constexpr auto UserProcHourlySql = R"sql(
				SELECT b.process_id, p.pid, p.start_time, p.uid, p.name,
				       b.hour_timestamp, b.upload_bytes, b.download_bytes, b.flow_count
				FROM bandwidth_hourly b
				INNER JOIN processes p ON b.process_id = p.process_id
				WHERE b.hour_timestamp >= ?1 AND p.uid = ?2
				ORDER BY b.hour_timestamp DESC, (b.upload_bytes + b.download_bytes) DESC
				LIMIT ?3;
			)sql";

			auto res = QueryProcessRollups(
				m_db,
				uidFilter.has_value() ? UserProcHourlySql : AdminProcHourlySql,
				query.processHourlySinceMs,
				procHourlyLimit,
				uidFilter);
			if (!res.HasValue())
			{
				return res.Error();
			}
			out.processHourly = std::move(res.Value());
		}

		{
			constexpr auto AdminProcDailySql = R"sql(
				SELECT b.process_id, p.pid, p.start_time, p.uid, p.name,
				       b.day_timestamp, b.upload_bytes, b.download_bytes, b.flow_count
				FROM bandwidth_daily b
				LEFT JOIN processes p ON b.process_id = p.process_id
				WHERE b.day_timestamp >= ?1
				ORDER BY b.day_timestamp DESC, (b.upload_bytes + b.download_bytes) DESC
				LIMIT ?2;
			)sql";
			constexpr auto UserProcDailySql = R"sql(
				SELECT b.process_id, p.pid, p.start_time, p.uid, p.name,
				       b.day_timestamp, b.upload_bytes, b.download_bytes, b.flow_count
				FROM bandwidth_daily b
				INNER JOIN processes p ON b.process_id = p.process_id
				WHERE b.day_timestamp >= ?1 AND p.uid = ?2
				ORDER BY b.day_timestamp DESC, (b.upload_bytes + b.download_bytes) DESC
				LIMIT ?3;
			)sql";

			auto res = QueryProcessRollups(
				m_db,
				uidFilter.has_value() ? UserProcDailySql : AdminProcDailySql,
				query.processDailySinceMs,
				procDailyLimit,
				uidFilter);
			if (!res.HasValue())
			{
				return res.Error();
			}
			out.processDaily = std::move(res.Value());
		}

		if (!uidFilter.has_value())
		{
			constexpr auto IfaceHourlySql = R"sql(
				SELECT interface_name, hour_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets
				FROM bandwidth_interface_hourly
				WHERE hour_timestamp >= ?1
				ORDER BY hour_timestamp DESC, (tx_bytes + rx_bytes) DESC
				LIMIT ?2;
			)sql";
			constexpr auto IfaceDailySql = R"sql(
				SELECT interface_name, day_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets
				FROM bandwidth_interface_daily
				WHERE day_timestamp >= ?1
				ORDER BY day_timestamp DESC, (tx_bytes + rx_bytes) DESC
				LIMIT ?2;
			)sql";

			auto ih = QueryInterfaceRollups(m_db, IfaceHourlySql, query.interfaceHourlySinceMs, ifaceHourlyLimit);
			if (!ih.HasValue())
			{
				return ih.Error();
			}
			out.interfaceHourly = std::move(ih.Value());

			auto id = QueryInterfaceRollups(m_db, IfaceDailySql, query.interfaceDailySinceMs, ifaceDailyLimit);
			if (!id.HasValue())
			{
				return id.Error();
			}
			out.interfaceDaily = std::move(id.Value());
		}

		if (auto res = tx.Commit(); !res)
		{
			return MakeError(query::TelemetryQueryErrorCode::QUERY_FAILED, res.message);
		}

		LOG_DEBUG("[storage] Completed history query uid_filtered={} closed_flows={} proc_hourly={} proc_daily={} iface_hourly={} iface_daily={}",
			uidFilter.has_value(),
			out.closedFlows.size(),
			out.processHourly.size(),
			out.processDaily.size(),
			out.interfaceHourly.size(),
			out.interfaceDaily.size());
		return out;
	}
}
