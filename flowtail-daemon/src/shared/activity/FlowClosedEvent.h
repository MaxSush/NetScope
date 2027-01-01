#pragma once

#include <model/FlowSnapshot.h>

namespace flowtail::processing
{
	struct FlowClosedEvent
	{
		flow::FlowSnapshot flowSnapshot;
	};
}