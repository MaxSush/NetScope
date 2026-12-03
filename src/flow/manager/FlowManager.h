#pragma once

#include "storage/FlowTable.h"
#include <pipeline/IContextProcessor.h>
#include <pipeline/ILifecycleProcessor.h>

namespace netscope::flow
{
	class FlowManager : public processing::IContextProcessor, public processing::ILifecycleProcessor
	{
	public:
		FlowManager() = default;

		void Process(processing::ProcessingContext& context) override;
		void Process(processing::LifecycleContext& context) override;
		void OnShutdown(processing::LifecycleContext& context) override;

		void CleanUpExpired(Steady_TimePoint now) override;

		std::vector<FlowSnapshot> GetSnapshot() const;

		size_t ActiveFlowCount() const { return m_Table.Size(); }

		void Clear();

	private:
		FlowTable m_Table;

	};
}