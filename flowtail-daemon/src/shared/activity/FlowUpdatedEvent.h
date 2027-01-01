#pragma once

#include <model/FlowSnapshot.h>

namespace flowtail::processing
{
	struct FlowUpdatedEvent
	{
		flow::FlowSnapshot flowSnapshot;
	};
}