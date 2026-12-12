#pragma once
#include <database/IDatabase.h>
#include "IFlowRepository.h"

namespace netscope::storage
{
	class FlowRepository : IFlowRepository
	{
	public:
		explicit FlowRepository(IDatabase& database);

		DatabaseResult Upsert(const flow::FlowSnapshot& flowSnapshot, int64_t processId, const std::optional<std::string>& hostname, const std::optional<std::string>& interfaceName) override;
		//Expected<std::vector<FlowView>, DatabaseResult> FindByProcess(uint64_t processId) override;
		//DatabaseResult Close(uint64_t flowId) override;
		DatabaseResult CloseStaleFlows(CloseReason reason);

	private:
		IDatabase& m_db;
	};
}