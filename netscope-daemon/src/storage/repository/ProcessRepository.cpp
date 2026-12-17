#include "ProcessRepository.h"
#include <limits>
#include <memory>
#include <database/Statement.h>
#include <fmt/core.h>

namespace netscope::storage
{
	namespace
	{
		Expected<std::optional<uint32_t>, DatabaseResult> ReadOptionalUid(Statement& statement, int column)
		{
			if (statement.IsNull(column))
			{
				return std::optional<uint32_t>{ std::nullopt };
			}
			const int64_t raw = static_cast<int64_t>(statement.GetInt64(column));
			if (raw < 0 || raw > static_cast<int64_t>(std::numeric_limits<uint32_t>::max()))
			{
				return DatabaseResult::Failure(
					DatabaseStatus::FAILED,
					DatabaseError::STEP_FAILED,
					fmt::format("Process uid out of uint32 range: {}", raw));
			}
			return std::optional<uint32_t>{ static_cast<uint32_t>(raw) };
		}
	}

	ProcessRepository::ProcessRepository(IDatabase& database)
		: m_db(database)
	{
	}

	DatabaseResult ProcessRepository::Upsert(const process::ProcessInfo& process)
	{
		const bool hasParentPid = (process.parent_pid != 0);
		const bool hasParentStart = (process.parent_start_time != 0);
		if (hasParentPid != hasParentStart)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::BIND_FAILED,
				"Invalid parent identity: parent_pid and parent_start_time must both be zero or both non-zero");
		}

		constexpr auto UpsertSql = R"sql(
			INSERT INTO processes
			(
				pid,
				start_time,
				end_time,
				name,
				exe_path,
				parent_pid,
				parent_start_time,
				uid
			)
			VALUES
			(
				?, ?, ?, ?, ?, ?, ?, ?
			)
			ON CONFLICT(pid, start_time)
			DO UPDATE SET
				end_time = excluded.end_time,
				name = excluded.name,
				exe_path = excluded.exe_path,
				parent_pid = COALESCE(processes.parent_pid, excluded.parent_pid),
				parent_start_time = COALESCE(processes.parent_start_time, excluded.parent_start_time),
				uid = COALESCE(processes.uid, excluded.uid);
		)sql";

		std::unique_ptr<Statement> statement;
		auto result = m_db.Prepare(UpsertSql, statement);
		if (!result)
		{
			return result;
		}

		// Binding
		result = statement->Bind(1, process.pid);
		if(!result)
			return result;

		result = statement->Bind(2, process.start_time);
		if(!result)
			return result;

		if (process.end_time.has_value())
		{
			result = statement->Bind(3, process.end_time.value());
		}
		else
		{
			result = statement->BindNull(3);
		}
		if(!result)
			return result;

		result = statement->Bind(4, process.name);
		if(!result)
			return result;

		result = statement->Bind(5, process.exe_path);
		if (!result)
			return result;

		result = hasParentPid ? statement->Bind(6, process.parent_pid) : statement->BindNull(6);
		if (!result)
			return result;

		result = hasParentStart ? statement->Bind(7, process.parent_start_time) : statement->BindNull(7);
		if (!result)
			return result;

		result = process.uid.has_value()
			? statement->Bind(8, static_cast<int64_t>(*process.uid))
			: statement->BindNull(8);
		if (!result)
			return result;

		if (statement->Execute() != StepResult::DONE)
		{
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::STEP_FAILED, "Sql Step execution Failed.");
		}
		return DatabaseResult::Ok();
	}

	Expected<process::ProcessInfo, DatabaseResult> ProcessRepository::Find(uint32_t pid, uint64_t startTime)
	{
		constexpr auto FindSql = R"sql(
			SELECT
				pid,
				start_time,
				end_time,
				name,
				exe_path,
				parent_pid,
				parent_start_time,
				uid
			FROM processes
			WHERE pid = ?
			AND start_time = ?;
		)sql";

		std::unique_ptr<Statement> statement;

		auto result = m_db.Prepare(FindSql, statement);
		if (!result)
		{
			return result;
		}

		result = statement->Bind(1, pid);
		if (!result)
		{
			return result;
		}
		result = statement->Bind(2, startTime);
		if (!result)
		{
			return result;
		}

		auto step = statement->Execute();
		if (step == StepResult::DONE)
		{
			return DatabaseResult::Failure(DatabaseStatus::NOT_FOUND, DatabaseError::NONE, fmt::format("Row Not Found with pid: {}, start_time: {}", pid, startTime));
		}
		else if (step == StepResult::ERROR)
		{
			return DatabaseResult::Failure(DatabaseStatus::FAILED, DatabaseError::STEP_FAILED, "Sql Step execution Failed.");
		}

		auto uidRes = ReadOptionalUid(*statement, 7);
		if (!uidRes.HasValue())
		{
			return uidRes.Error();
		}

		process::ProcessInfo process{};
		process.pid = statement->GetInt32(0);
		process.start_time = statement->GetInt64(1);
		if (!statement->IsNull(2))
		{
			process.end_time = statement->GetInt64(2);
		}
		process.name = statement->GetText(3);
		process.exe_path = statement->GetText(4);
		process.parent_pid = statement->IsNull(5) ? 0u : statement->GetInt32(5);
		process.parent_start_time = statement->IsNull(6) ? 0ULL : statement->GetInt64(6);
		process.uid = uidRes.Value();

		return process;
	}

	Expected<int64_t, DatabaseResult> ProcessRepository::GetProcessId(uint32_t pid, uint64_t startTime)
	{
		constexpr auto Sql = R"sql(
			SELECT process_id FROM processes
			WHERE pid = ? AND start_time = ?;
		)sql";

		std::unique_ptr<Statement> statement;
		auto result = m_db.Prepare(Sql, statement);
		if (!result)
		{
			return result;
		}

		result = statement->Bind(1, pid);
		if (!result)
		{
			return result;
		}

		result = statement->Bind(2, startTime);
		if (!result)
		{
			return result;
		}

		auto step = statement->Execute();
		if (step == StepResult::ROW)
		{
			return static_cast<int64_t>(statement->GetInt64(0));
		}
		else if (step == StepResult::DONE)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::NOT_FOUND, DatabaseError::NONE,
				fmt::format("Process not found: pid{}, start_time = {}", pid, startTime)
			);
		}
		return DatabaseResult::Failure(
			DatabaseStatus::FAILED, DatabaseError::STEP_FAILED,
			"Failed to get process_id"
		);
	}

	Expected<std::vector<OpenProcessRecord>, DatabaseResult> ProcessRepository::GetOpenProcesses()
	{
		constexpr auto Sql = R"sql(
			SELECT process_id, pid, start_time, name, exe_path, parent_pid, parent_start_time, uid
			FROM processes
			WHERE end_time IS NULL;
		)sql";

		std::unique_ptr<Statement> statement;
		auto result = m_db.Prepare(Sql, statement);
		if (!result)
		{
			return result;
		}

		std::vector<OpenProcessRecord> records;
		StepResult step = StepResult::DONE;
		while ((step = statement->Execute()) == StepResult::ROW)
		{
			auto uidRes = ReadOptionalUid(*statement, 7);
			if (!uidRes.HasValue())
			{
				return uidRes.Error();
			}

			OpenProcessRecord rec{};
			rec.processId = static_cast<int64_t>(statement->GetInt64(0));
			rec.info.pid = statement->GetInt32(1);
			rec.info.start_time = statement->GetInt64(2);
			rec.info.name = statement->GetText(3);
			rec.info.exe_path = statement->GetText(4);
			rec.info.parent_pid = statement->IsNull(5) ? 0u : statement->GetInt32(5);
			rec.info.parent_start_time = statement->IsNull(6) ? 0ULL : statement->GetInt64(6);
			rec.info.uid = uidRes.Value();
			records.push_back(std::move(rec));
		}

		if (step == StepResult::ERROR)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::STEP_FAILED,
				"ProcessRepository::GetOpenProcesses -> Sql Step execution Failed.");
		}

		return records;
	}

	DatabaseResult ProcessRepository::CloseProcessById(int64_t processId, int64_t endTimeMs)
	{
		constexpr auto Sql = R"sql(
			UPDATE processes
			SET end_time = ?
			WHERE process_id = ? AND end_time IS NULL;
		)sql";

		std::unique_ptr<Statement> statement;
		auto result = m_db.Prepare(Sql, statement);
		if (!result)
		{
			return result;
		}

		result = statement->Bind(1, endTimeMs);
		if (!result)
		{
			return result;
		}

		result = statement->Bind(2, processId);
		if (!result)
		{
			return result;
		}

		if (statement->Execute() != StepResult::DONE)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED,
				DatabaseError::EXECUTE_FAILED,
				"ProcessRepository::CloseProcessById -> Sql Step execution Failed.");
		}

		return DatabaseResult::Ok();
	}

}
