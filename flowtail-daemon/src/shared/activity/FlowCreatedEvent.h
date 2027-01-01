#pragma once
#include <model/FlowSnapshot.h>
#include <model/ProcessInfo.h>

namespace flowtail::processing
{
	struct FlowCreatedEvent
	{
		flow::FlowSnapshot flowSnapshot;
		process::ProcessInfo process;
	};
}