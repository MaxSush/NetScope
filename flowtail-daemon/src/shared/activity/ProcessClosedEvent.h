#pragma once

#include <model/ProcessInfo.h>

namespace flowtail::processing
{
	struct ProcessClosedEvent
	{
		process::ProcessInfo processInfo;
	};
}