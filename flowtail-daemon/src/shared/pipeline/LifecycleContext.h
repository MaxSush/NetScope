#pragma once
#include <time/TimeUtils.h>
#include <vector>

namespace flowtail::flow
{
	struct FlowResult;
}
namespace flowtail::process
{
	struct ProcessResult;
}

namespace flowtail::processing
{
	struct LifecycleContext
	{
		explicit LifecycleContext(Steady_TimePoint now) : now(now) {}

		LifecycleContext(const LifecycleContext&) = delete;
		LifecycleContext& operator=(const LifecycleContext&) = delete;

		Steady_TimePoint now;

		std::vector<process::ProcessResult> exitedProcess;

		std::vector<flow::FlowResult> flowChanges;
	};
}