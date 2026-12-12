#pragma once

#include "IProcessRepository.h"
#include <database/IDatabase.h>
#include <vector>

namespace netscope::storage
{
	struct OpenProcessRecord
	{
		int64_t processId = 0;
		process::ProcessInfo info;
	};

	class ProcessRepository : IProcessRepository
	{
	public:
		explicit ProcessRepository(IDatabase& database);

		// Inherited via IProcessRepository
		DatabaseResult Upsert(const process::ProcessInfo& process) override;

		Expected<process::ProcessInfo, DatabaseResult> Find(uint32_t pid, uint64_t startTime) override;

		Expected<int64_t, DatabaseResult> GetProcessId(uint32_t pid, uint64_t startTime) override;

		Expected<std::vector<OpenProcessRecord>, DatabaseResult> GetOpenProcesses();

		DatabaseResult CloseProcessById(int64_t processId, int64_t endTimeMs);

	private:
		IDatabase& m_db;
	};

}