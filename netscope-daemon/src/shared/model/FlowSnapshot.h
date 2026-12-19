#pragma once

#include <cstdint>
#include <optional>
#include "FlowKey.h"
#include "FlowStatistics.h"
#include "FlowState.h"

#include <event/FlowTerminationInfo.h>
#include <event/NetworkEvent.h>
#include <time/TimeUtils.h>

namespace netscope::flow
{
	enum class InterfaceAttribution : uint8_t
	{
		UNKNOWN = 0,
		EXACT = 1,
		INFERRED = 2
	};

	inline constexpr const char* ToInterfaceAttributionString(InterfaceAttribution attribution)
	{
		switch (attribution)
		{
		case InterfaceAttribution::UNKNOWN:
			return "UNKNOWN";
		case InterfaceAttribution::EXACT:
			return "EXACT";
		case InterfaceAttribution::INFERRED:
			return "INFERRED";
		default:
			return "UNKNOWN";
		}
	}

	struct FlowSnapshot
	{
		FlowSnapshot(const NetworkEvent& event)
		{
			source = Endpoint{ event.sourceAddress, event.sourcePort };
			destination = Endpoint{ event.destinationAddress, event.destinationPort };
			protocol = event.protocol;
			pid = event.pid;
			terminationInfo = event.close;
			ifindex = event.ifindex;
			interfaceAttribution = (event.ifindex != 0)
				? InterfaceAttribution::EXACT
				: InterfaceAttribution::UNKNOWN;
		}

		uint64_t flow_id = 0;

		FlowKey key;

		Endpoint source;
		Endpoint destination;

		Protocol protocol{ Protocol::UNKNOWN };

		pid_t pid;
		uint64_t process_start_time = 0;
		std::optional<uint32_t> uid;
		FlowStatistics statistics;

		System_TimePoint firstSeen;
		System_TimePoint lastSeen;
		
		Duration IdleTime;

		FlowState state = FlowState::ACTIVE;

		FlowTerminationInfo terminationInfo{};

		uint32_t ifindex = 0;
		InterfaceAttribution interfaceAttribution = InterfaceAttribution::UNKNOWN;
		bool routeResolutionAttempted = false;

		inline bool HasExactInterface() const
		{
			return ifindex != 0 && interfaceAttribution == InterfaceAttribution::EXACT;
		}

		inline bool HasInferredInterface() const
		{
			return ifindex != 0 && interfaceAttribution == InterfaceAttribution::INFERRED;
		}

		inline bool IsIdle(Duration timeout) const
		{
			return IdleTime >= timeout;
		}
	};
}