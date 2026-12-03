#pragma once
#include <sys/types.h>
#include <string>
#include <cstdint>
#include <model/FlowStatistics.h>

namespace netscope::flow
{
	struct ProcessView
	{
		pid_t pid = 0;
		uint64_t startTime = 0;
		std::string processName;
		bool exited = false;

		FlowStatistics statistics;

		size_t activeConnections = 0;
		size_t idleConnections = 0;
		size_t closeConnections = 0;

		uint32_t ifindex = 0;
	};
}