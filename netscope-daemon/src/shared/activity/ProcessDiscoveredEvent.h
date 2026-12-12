#pragma once

#include <model/ProcessInfo.h>

namespace netscope::processing
{
	// Emitted when NetScope first registers a process in its observed state
	// (processInfo.start_time remains the OS process creation timestamp).
	struct ProcessDiscoveredEvent
	{
		process::ProcessInfo processInfo;
	};
}
